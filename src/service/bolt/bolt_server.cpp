#include "service/bolt/bolt_server.hpp"

#include "service/bolt/packstream/decoder.hpp"
#include "service/bolt/websocket.hpp"

#include <folly/IPAddress.h>
#include <folly/coro/Invoke.h>
#include <folly/coro/Task.h>
#include <folly/io/async/EventBaseManager.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <exception>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <vector>

namespace eugraph {
namespace service {
namespace bolt {

namespace {
/// Read-buffer geometry. kReadBufSize is what a connection starts with; kMinReadTailroom
/// is the point at which the consumed prefix is reclaimed (see getReadBuffer).
constexpr size_t kReadBufSize = 65536;
constexpr size_t kMinReadTailroom = 8192;
} // namespace

struct ListenerState {
    std::shared_ptr<folly::EventBase> evb;
    std::shared_ptr<folly::AsyncServerSocket> socket;
    std::unique_ptr<ListenerAcceptCallback> accept_callback;
    std::thread thread;
};

#if defined(_WIN32)
namespace {
std::mutex g_abandoned_listeners_mutex;

std::vector<std::unique_ptr<ListenerState>>* abandonedListeners() {
    // Deliberately leaked until process exit: after a timed-out acceptStopped()
    // a callback may still be queued, and destroying its EventBase/
    // AsyncServerSocket after the loop stopped is unsafe (RemoteAcceptor::stop
    // would run on a dead loop). Preserving the objects is safer than a UAF.
    static auto* abandoned = new std::vector<std::unique_ptr<ListenerState>>();
    return abandoned;
}
} // namespace
#endif

// ==================== BoltConnection ====================

BoltConnection::BoltConnection(folly::AsyncSocket::UniquePtr socket, service::GraphService& service)
    : socket_(std::move(socket)), service_(service), session_(service_) {
#if defined(_WIN32)
    connection_event_base_ = socket_ ? socket_->getEventBase() : nullptr;
#endif
    closed_ = std::make_shared<std::atomic<bool>>(false);
    session_.setConnectionClosedFlag(closed_);
}

BoltConnection::~BoltConnection() {
#if defined(_WIN32)
    if (live_connections_counter_)
        live_connections_counter_->fetch_sub(1, std::memory_order_relaxed);
#endif
    spdlog::debug("[bolt] connection destroyed");
}

void BoltConnection::start() {
    folly::SocketAddress peerAddr;
    socket_->getPeerAddress(&peerAddr);
    spdlog::info("[bolt] new connection from {}", peerAddr.describe());
    socket_->setReadCB(this);
}

void BoltConnection::setBookmarkGenerator(std::function<uint64_t()> fn) {
    session_.setBookmarkGenerator(std::move(fn));
}

void BoltConnection::setBoltPort(uint16_t port) {
    session_.setBoltPort(port);
}

void BoltConnection::getReadBuffer(void** buf, size_t* len) {
    if (!read_buf_) {
        read_buf_ = folly::IOBuf::create(kReadBufSize);
    }
    // trimStart() only advances the data pointer; it never reclaims the space in front
    // of it. Residual bytes are the norm here, not an exception: processMessage() returns
    // as soon as the bytes of the current message are consumed, and a partially received
    // chunk header/data stays behind for the next read. So length() rarely reaches 0,
    // and a buffer that is only ever refilled "when empty" would march its offset to the
    // end and then hand folly a zero-length buffer -- folly raises
    // "getReadBuffer() returned empty buffer" and the connection is dropped.
    //
    // Reclaim the consumed prefix by moving whatever is still unconsumed into a fresh
    // buffer, whenever the tail is too small to read into.
    if (read_buf_->tailroom() < kMinReadTailroom) {
        if (read_buf_->isChained()) {
            read_buf_->coalesce();
        }
        const size_t pending = read_buf_->length();
        auto moved = folly::IOBuf::create(std::max(kReadBufSize, pending + kMinReadTailroom));
        if (pending > 0) {
            // coalesce() above guarantees a single, contiguous segment.
            std::memcpy(moved->writableData(), read_buf_->data(), pending);
            moved->append(pending);
        }
        read_buf_ = std::move(moved);
    }
    *buf = read_buf_->writableTail();
    *len = read_buf_->tailroom();
}

void BoltConnection::readDataAvailable(size_t len) noexcept {
    // IO callbacks are invoked on a raw `this`. closeConnection() removes the
    // connection from BoltServer's active set; without a strong reference for
    // the whole callback, the last owner can be released inside a nested
    // closeConnection() and the remainder of this callback would use freed
    // memory (observed under ASan for a rejected WebSocket Origin).
    auto self = shared_from_this();
    try {
        if (!read_buf_)
            return;
        read_buf_->append(len);
        if (phase_ == Phase::CLOSED || close_after_write_)
            return;

        if (transport_ == Transport::DETECTING) {
            detectProtocol();
            // detectProtocol may call processWsHandshake which can fail and
            // call closeConnection — bail out if the connection is closed.
            if (phase_ == Phase::CLOSED)
                return;
            if (transport_ == Transport::DETECTING)
                return; // Need more data
        }

        if (transport_ == Transport::WS_HANDSHAKE) {
            processWsHandshake();
            return;
        }

        if (transport_ == Transport::WS_FRAMED) {
            processWsFrame();
            return;
        }

        // BOLT_RAW — existing handshake + chunked-transfer logic. The Bolt
        // handshake preamble is always 20 bytes (magic + four proposal slots);
        // wait for the full preamble before negotiating so TCP fragmentation
        // cannot truncate the proposal list or leave proposals in the stream.
        if (phase_ == Phase::HANDSHAKE) {
            if (read_buf_->length() < 20)
                return;
            processHandshake();
            if (phase_ == Phase::CLOSED || close_after_write_ || !read_buf_ || read_buf_->length() == 0)
                return;
        }

        if (phase_ == Phase::MESSAGES) {
            processMessage();
        }
    } catch (const std::exception& e) {
        spdlog::error("[bolt] connection error: {}", e.what());
        closeConnection();
    }
}

void BoltConnection::readEOF() noexcept {
    auto self = shared_from_this();
    spdlog::debug("[bolt] connection EOF");
    closeConnection();
}

void BoltConnection::readErr(const folly::AsyncSocketException& ex) noexcept {
    auto self = shared_from_this();
    spdlog::error("[bolt] read error: {}", ex.what());
    closeConnection();
}

void BoltConnection::writeSuccess() noexcept {
    auto self = shared_from_this();
    writing_ = false;
    if (close_after_write_) {
        closeConnection();
        return;
    }
    // If there's more data to write, write it
    // For now, done.
}

void BoltConnection::writeErr(size_t /*bytesWritten*/, const folly::AsyncSocketException& ex) noexcept {
    auto self = shared_from_this();
    spdlog::error("[bolt] write error: {}", ex.what());
    closeConnection();
}

void BoltConnection::processHandshake() {
    if (!read_buf_ || read_buf_->length() < 20)
        return;
    auto data = read_buf_->data();
    auto len = read_buf_->length();

    auto response = session_.negotiateHandshake(data, len);

    if (response.empty()) {
        // Negotiation failed
        spdlog::error("[bolt] handshake negotiation failed");
        closeConnection();
        return;
    }
    const bool rejected = session_.isClosed();

    // Trim only the handshake preamble (20 bytes standard).
    // Keep any extra bytes that arrived with the handshake packet
    // — they are part of the next message (HELLO).
    const size_t consumed = std::min(len, size_t(20));
    read_buf_->trimStart(consumed);
    if (read_buf_->length() == 0)
        read_buf_.reset();

    // Handshake response is NOT chunked — write raw bytes directly.
    auto buf = folly::IOBuf::copyBuffer(response.data(), response.size());
    if (rejected) {
        // Send the 0.0 rejection response, then close without ever entering
        // message dispatch (the session must not be revivable by RESET).
        spdlog::info("[bolt] closing connection after rejecting Bolt handshake");
        close_after_write_ = true;
        socket_->writeChain(this, std::move(buf));
        return;
    }
    phase_ = Phase::MESSAGES;
    socket_->writeChain(this, std::move(buf));
}

void BoltConnection::processMessage() {
    // Bolt v5.1 chunked transfer encoding:
    //   uint16 chunk_size (big-endian), max 16383
    //   chunk_size bytes of message data
    //   ... more data chunks ...
    //   uint16 0x0000 (end-of-message terminator)
    // Accumulate data chunks until 0x0000, then decode as one message.

    while (read_buf_ && read_buf_->length() >= 2) {
        auto data = read_buf_->data();
        auto len = read_buf_->length();

        uint16_t chunk_size = (static_cast<uint16_t>(data[0]) << 8) | static_cast<uint16_t>(data[1]);

        if (chunk_size == 0) {
            // End-of-message terminator
            read_buf_->trimStart(2);

            if (message_accumulator_.empty()) {
                // Stray terminator (or keep-alive noop), ignore
                continue;
            }

            // Hand the assembled message to the coroutine pipeline and
            // return immediately. This read callback must not block the
            // EventBase; other Bolt connections share this thread.
            std::vector<uint8_t> message = std::move(message_accumulator_);
            message_accumulator_.clear();
            if (message_processing_) {
                // A RESET must abort the statement that is currently running,
                // but the statement occupies this connection's single message
                // slot. Arm the session's cancel flag before queueing the RESET,
                // otherwise it would only be handled after the query finished.
                // Bolt messages are a tiny struct marker (0xB0-0xBF) followed
                // by the message tag; RESET is B0 0F.
                if (message.size() >= 2 && (message[0] & 0xF0) == 0xB0 && message[1] == tags::RESET) {
                    spdlog::info("[bolt] RESET arrived while a statement is in flight; arming cancel");
                    session_.requestCancel();
                }
                pending_messages_.push_back(std::move(message));
#if defined(_WIN32)
                if (queued_message_hook_for_test_)
                    queued_message_hook_for_test_();
#endif
            } else {
                dispatchMessage(std::move(message));
            }
            // Continue loop for pipelined messages
        } else {
            // Data chunk
            if (chunk_size > BOLT_MAX_CHUNK_SIZE) {
                spdlog::warn("[bolt] chunk size {} exceeds max {}, closing", chunk_size, BOLT_MAX_CHUNK_SIZE);
                sendResponse(session_.makeFailure("ProtocolError", "Chunk size exceeds maximum"));
                message_accumulator_.clear();
                closeConnection();
                return;
            }

            size_t needed = size_t(2) + chunk_size; // header + data
            if (len < needed) {
                // Incomplete chunk: wait for more data
                return;
            }

            if (message_accumulator_.size() + chunk_size > BOLT_MAX_MESSAGE_SIZE) {
                spdlog::error("[bolt] assembled message exceeds {} byte limit", BOLT_MAX_MESSAGE_SIZE);
                sendResponse(session_.makeFailure("ProtocolError", "Message size exceeds server limit"));
                message_accumulator_.clear();
                closeConnection();
                return;
            }

            const uint8_t* chunk_data = data + 2;
            message_accumulator_.insert(message_accumulator_.end(), chunk_data, chunk_data + chunk_size);
            read_buf_->trimStart(needed);
            // Continue loop to read next chunk header or terminator
        }
    }
}

void BoltConnection::dispatchMessage(std::vector<uint8_t> message) {
    message_processing_ = true;
#if defined(_WIN32)
    PendingMessageGuard pending_guard(message_drain_tracker_);
#else
    struct NoopPendingGuard {};
    NoopPendingGuard pending_guard;
#endif
    try {
        auto self = shared_from_this();

        // Run BoltSession/query evaluation on the graph compute pool so the
        // socket EventBase stays free for other connections. Responses and
        // per-connection bookkeeping are marshalled back to this socket's
        // EventBase via SemiFuture::via.
        folly::Executor* compute = service_.computeExecutor();
        folly::Executor* fallback = socket_->getEventBase();
        if (!compute)
            compute = fallback;
        folly::Executor::KeepAlive<> compute_ka = compute;

        auto task = folly::coro::co_invoke(
            [self, message = std::move(message)]() mutable -> folly::coro::Task<std::vector<uint8_t>> {
                try {
                    co_return co_await self->session_.processMessage(message.data(), message.size());
                } catch (const packstream::DecodeError& e) {
                    spdlog::error("[bolt] decode error: {}", e.what());
                    co_return self->session_.makeFailure("ProtocolError", e.what());
                } catch (const std::exception& e) {
                    spdlog::error("[bolt] session error: {}", e.what());
                    co_return self->session_.makeFailureFor(e);
                }
            });
        std::move(task)
            .scheduleOn(std::move(compute_ka))
            .start()
            .via(socket_->getEventBase())
            .thenTry(
                [self, pending_guard = std::move(pending_guard)](folly::Try<std::vector<uint8_t>>&& result) mutable {
                    std::vector<uint8_t> response;
                    if (result.hasValue()) {
                        response = std::move(result.value());
                    } else if (result.hasException()) {
                        spdlog::error("[bolt] async message failed: {}", result.exception().what());
                    }
                    try {
                        self->finishMessage(std::move(response));
                    } catch (const std::exception& e) {
                        spdlog::error("[bolt] message completion failed: {}", e.what());
                        self->message_processing_ = false;
                        self->pending_messages_.clear();
                        self->session_.abandonStream(true);
                        self->closeConnection();
                    }
                });
    } catch (...) {
        message_processing_ = false;
        pending_messages_.clear();
        session_.abandonStream(true);
        closeConnection();
        throw;
    }
}

void BoltConnection::finishMessage(std::vector<uint8_t> response) {
#if defined(_WIN32)
    auto notify_finished = [this]() {
        if (message_finished_hook_for_test_)
            message_finished_hook_for_test_();
    };
#endif
    if (phase_ == Phase::CLOSED) {
        // The socket is gone and the in-flight message has just finished, so no
        // coroutine is running: this is the safe moment to drop the stream. Both
        // this and closeConnection() run on the EventBase thread, so
        // message_processing_ needs no synchronisation. The pending guard is
        // released by the completion callback after this returns, so the drain
        // count decrements only after the stream has been abandoned.
        pending_messages_.clear();
        message_processing_ = false;
        session_.abandonStream(true);
#if defined(_WIN32)
        notify_finished();
#endif
        return;
    }

    if (session_.isClosed()) {
        if (!response.empty())
            sendResponse(std::move(response));
        pending_messages_.clear();
        message_processing_ = false;
        closeConnection();
#if defined(_WIN32)
        notify_finished();
#endif
        return;
    }

    sendResponse(std::move(response));
    message_processing_ = false;

    if (!pending_messages_.empty()) {
        auto next = std::move(pending_messages_.front());
        pending_messages_.pop_front();
        dispatchMessage(std::move(next));
    }
#if defined(_WIN32)
    notify_finished();
#endif
}

void BoltConnection::sendResponse(std::vector<uint8_t> data) {
    if (data.empty() || phase_ == Phase::CLOSED || !socket_)
        return;

    // Streaming PULL responses are already Bolt chunked, possibly containing
    // multiple data chunks before their final 0x0000 terminator. Validate the
    // whole stream instead of only checking the first chunk, otherwise large
    // messages split into multiple chunks get incorrectly wrapped again.
    auto isChunkedResponse = [](const std::vector<uint8_t>& data) {
        size_t pos = 0;
        bool saw_data_chunk = false;
        bool saw_terminator = false;
        while (pos < data.size()) {
            if (pos + 2 > data.size())
                return false;
            uint16_t chunk_size = (static_cast<uint16_t>(data[pos]) << 8) | data[pos + 1];
            pos += 2;
            if (chunk_size == 0) {
                saw_terminator = true;
                continue;
            }
            if (chunk_size > BOLT_MAX_CHUNK_SIZE || pos + chunk_size > data.size())
                return false;
            saw_data_chunk = true;
            pos += chunk_size;
        }
        return saw_data_chunk && saw_terminator;
    };

    auto appendRawChunked = [](std::vector<uint8_t>& out, const std::vector<uint8_t>& data) {
        size_t offset = 0;
        do {
            size_t chunk_size = std::min<size_t>(BOLT_MAX_CHUNK_SIZE, data.size() - offset);
            if (chunk_size == 0)
                break;
            out.push_back(static_cast<uint8_t>((chunk_size >> 8) & 0xFF));
            out.push_back(static_cast<uint8_t>(chunk_size & 0xFF));
            out.insert(out.end(), data.begin() + offset, data.begin() + offset + chunk_size);
            offset += chunk_size;
        } while (offset < data.size());
        out.push_back(0x00);
        out.push_back(0x00);
    };

    std::vector<uint8_t> body;
    if (isChunkedResponse(data)) {
        body = std::move(data);
    } else {
        appendRawChunked(body, data);
    }

    std::vector<uint8_t> out;
    if (transport_ == Transport::WS_FRAMED) {
        // Wrap chunked Bolt message in WebSocket binary frame
        out = websocket::buildFrame(body.data(), body.size(), websocket::Opcode::BINARY);
    } else {
        out = std::move(body);
    }

    auto buf = folly::IOBuf::copyBuffer(out.data(), out.size());
    socket_->writeChain(this, std::move(buf));
}

void BoltConnection::closeConnection() {
    if (phase_ == Phase::CLOSED)
        return;
    phase_ = Phase::CLOSED;
    message_accumulator_.clear();
    pending_messages_.clear();
    // Let a PULL that is still draining a result notice that nobody is listening.
    if (closed_) {
        closed_->store(true, std::memory_order_relaxed);
    }
    session_.requestCancel();
    // If no message is in flight the stream is suspended and can be dropped right
    // here (rollback included); otherwise finishMessage() does it once the in-flight
    // task completes. Both run on this EventBase thread, so this is not a race.
    if (!message_processing_) {
        session_.abandonStream(true);
    }

    // Keep a self-reference so the connection is not destroyed while
    // we're still inside this method (removeConnection may drop the
    // last shared_ptr).
    auto self = shared_from_this();

    if (server_) {
        server_->removeConnection(this);
    }
    if (socket_) {
        socket_->close();
        socket_.reset();
    }
    read_buf_.reset();
    write_buf_.reset();
}

// ==================== Transport detection & WebSocket ====================

void BoltConnection::detectProtocol() {
    auto data = read_buf_->data();
    auto len = read_buf_->length();

    if (len < 4)
        return; // Need more data

    // WebSocket upgrade: HTTP request starts with "GET "
    if (data[0] == 'G' && data[1] == 'E' && data[2] == 'T' && data[3] == ' ') {
        spdlog::info("[bolt] detected WebSocket upgrade request");
        transport_ = Transport::WS_HANDSHAKE;
        processWsHandshake();
        return;
    }

    // Bolt raw: magic bytes 0x60 0x60 0xB0 0x17
    transport_ = Transport::BOLT_RAW;
    spdlog::debug("[bolt] detected raw Bolt connection");
    // Fall through to normal handshake processing in readDataAvailable
}

void BoltConnection::processWsHandshake() {
    auto data = read_buf_->data();
    auto len = read_buf_->length();

    size_t header_end = websocket::findHeaderEnd(data, len);
    if (header_end == 0) {
        if (len > 65536) {
            spdlog::error("[bolt] WebSocket handshake header too large, closing");
            closeConnection();
        }
        return; // Need more data
    }

    websocket::HandshakeRequest request;
    if (!websocket::parseHandshakeRequest(data, header_end, request)) {
        spdlog::error("[bolt] WebSocket handshake: missing or invalid Sec-WebSocket-Key/Upgrade");
        closeConnection();
        return;
    }

    if (request.has_origin && server_ != nullptr && !server_->originAllowed(request.origin)) {
        spdlog::warn("[bolt] rejecting WebSocket Origin '{}'", request.origin.substr(0, 200));
        std::string forbidden = websocket::buildForbiddenResponse();
        auto buf = folly::IOBuf::copyBuffer(forbidden.data(), forbidden.size());
        close_after_write_ = true;
        socket_->writeChain(this, std::move(buf));
        return;
    }

    std::string response = websocket::buildHandshakeResponse(request.key);
    auto buf = folly::IOBuf::copyBuffer(response.data(), response.size());
    socket_->writeChain(this, std::move(buf));

    // Consume the HTTP request bytes
    read_buf_->trimStart(header_end);
    if (read_buf_->length() == 0)
        read_buf_.reset();

    // WebSocket connections still perform the Bolt handshake inside WS frames
    transport_ = Transport::WS_FRAMED;
    // phase_ stays HANDSHAKE — first WS binary frame carries the Bolt magic+versions
    spdlog::info("[bolt] WebSocket upgrade complete, waiting for Bolt handshake");

    // Process any data that arrived after the HTTP headers
    if (read_buf_ && read_buf_->length() > 0)
        processWsFrame();
}

void BoltConnection::processWsFrame() {
    while (read_buf_ && read_buf_->length() >= 2) {
        auto data = read_buf_->data();
        auto len = read_buf_->length();

        websocket::FrameHeader hdr;
        if (!websocket::tryParseFrameHeader(data, len, hdr))
            return; // Incomplete header — wait for more data

        if (hdr.payload_len > websocket::kMaxFramePayload) {
            spdlog::error("[bolt] WebSocket frame payload {} exceeds max {}", hdr.payload_len,
                          websocket::kMaxFramePayload);
            closeConnection();
            return;
        }

        size_t frame_total = hdr.header_size + hdr.payload_len;
        if (len < frame_total)
            return; // Incomplete frame — wait for more data

        // We have a complete frame
        uint8_t* payload_start = const_cast<uint8_t*>(data) + hdr.header_size;

        // Unmask if needed (client → server MUST mask per RFC 6455)
        if (hdr.mask) {
            websocket::unmaskPayload(payload_start, hdr.payload_len, hdr.mask_key);
        }

        switch (hdr.opcode) {
        case websocket::Opcode::BINARY:
        case websocket::Opcode::TEXT: {
            if (!hdr.fin) {
                // Fragmented frame — accumulate and wait for continuation
                // TODO: support fragmented messages if needed
                spdlog::warn("[bolt] fragmented WebSocket frames not yet supported, closing");
                closeConnection();
                return;
            }

            if (phase_ == Phase::HANDSHAKE) {
                if (hdr.payload_len < 20) {
                    spdlog::error("[bolt] WebSocket Bolt handshake too short: {} bytes", hdr.payload_len);
                    closeConnection();
                    return;
                }
                // First WS message is the Bolt handshake (magic + versions)
                auto response = session_.negotiateHandshake(payload_start, hdr.payload_len);
                if (response.empty()) {
                    spdlog::error("[bolt] WebSocket Bolt handshake negotiation failed");
                    closeConnection();
                    return;
                }
                const bool rejected = session_.isClosed();
                // Handshake response (4 bytes version) is NOT chunked — wrap directly
                auto frame = websocket::buildFrame(response.data(), response.size(), websocket::Opcode::BINARY);
                auto buf = folly::IOBuf::copyBuffer(frame.data(), frame.size());
                if (rejected) {
                    spdlog::info("[bolt] closing WebSocket connection after rejecting Bolt handshake");
                    close_after_write_ = true;
                    socket_->writeChain(this, std::move(buf));
                    return;
                }
                phase_ = Phase::MESSAGES;
                socket_->writeChain(this, std::move(buf));
            } else {
                // Feed WS frame payload through chunked transfer decoder.
                // Neo4j Browser sends Bolt messages with chunked transfer
                // encoding inside WebSocket binary frames.
                auto saved_buf = std::move(read_buf_);
                read_buf_ = folly::IOBuf::copyBuffer(payload_start, hdr.payload_len);
                processMessage();
                read_buf_ = std::move(saved_buf);
                if (phase_ == Phase::CLOSED || !read_buf_)
                    return;
            }
            break;
        }
        case websocket::Opcode::PING: {
            auto pong = websocket::buildPongFrame(payload_start, hdr.payload_len);
            auto pong_buf = folly::IOBuf::copyBuffer(pong.data(), pong.size());
            socket_->writeChain(this, std::move(pong_buf));
            break;
        }
        case websocket::Opcode::PONG:
            // Ignore unsolicited pongs
            break;
        case websocket::Opcode::CLOSE: {
            session_.requestCancel();
            auto close_frame = websocket::buildCloseFrame();
            auto close_buf = folly::IOBuf::copyBuffer(close_frame.data(), close_frame.size());
            socket_->writeChain(this, std::move(close_buf));
            closeConnection();
            return;
        }
        default:
            spdlog::debug("[bolt] ignoring WebSocket opcode {}", static_cast<int>(hdr.opcode));
            break;
        }

        read_buf_->trimStart(frame_total);
        if (read_buf_->length() == 0) {
            read_buf_.reset();
            return;
        }
    }
}

// ==================== BoltServer ====================

BoltServer::BoltServer(service::GraphService& service, uint16_t port, size_t io_threads,
                       std::chrono::milliseconds accept_stopped_timeout)
    : service_(service), port_(port), io_threads_(io_threads > 0 ? io_threads : 1),
      accept_stopped_timeout_(accept_stopped_timeout < std::chrono::milliseconds::zero()
                                  ? std::chrono::milliseconds::zero()
                                  : accept_stopped_timeout) {
#if defined(_WIN32)
    message_drain_tracker_ = std::make_shared<MessageDrainTracker>();
    live_connections_counter_ = std::make_shared<std::atomic<size_t>>(0);
#endif
}

BoltServer::~BoltServer() {
    stop();
}

#if defined(_WIN32)
bool BoltServer::waitForAcceptCallbacksStopped(size_t callback_count) {
    bool all_stopped = true;
    const size_t count = std::min(callback_count, listeners_.size());
    const auto deadline = std::chrono::steady_clock::now() + accept_stopped_timeout_;
    for (size_t i = 0; i < count; ++i) {
        auto& state = listeners_[i];
        if (!state || !state->accept_callback)
            continue;
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::max(deadline - std::chrono::steady_clock::now(), std::chrono::steady_clock::duration::zero()));
        if (!state->accept_callback->stopped().try_wait_for(remaining)) {
            spdlog::error("[bolt] acceptStopped() did not fire within {}ms for listener",
                          accept_stopped_timeout_.count());
            all_stopped = false;
        }
    }
    return all_stopped;
}

void BoltServer::releaseListenerResourcesOnPrimary() {
    if (listeners_.empty() || !listeners_.front() || !listeners_.front()->evb)
        return;
    auto* primary = listeners_.front()->evb.get();
    // Flush every worker before freeing callbacks on the primary EventBase:
    // folly may still have queued work that references them.
    for (size_t i = 1; i < listeners_.size(); ++i) {
        if (listeners_[i] && listeners_[i]->evb && listeners_[i]->thread.joinable())
            listeners_[i]->evb->runInEventBaseThreadAndWait([]() {});
    }
    primary->runInEventBaseThreadAndWait([this]() {
        if (listeners_.empty())
            return;
        if (listeners_.front()->socket)
            listeners_.front()->socket.reset();
        for (auto& state : listeners_) {
            if (state)
                state->accept_callback.reset();
        }
    });
}

void BoltServer::terminateAndJoinListenerThreads() {
    for (auto& state : listeners_) {
        if (state && state->evb)
            state->evb->terminateLoopSoon();
    }
    for (auto& state : listeners_) {
        if (state && state->thread.joinable())
            state->thread.join();
    }
}

void BoltServer::preserveOrClearListeners(bool preserve_on_timeout) {
    if (preserve_on_timeout && !listeners_.empty()) {
        const size_t preserved = listeners_.size();
        {
            std::lock_guard<std::mutex> lock(g_abandoned_listeners_mutex);
            auto* abandoned = abandonedListeners();
            abandoned->reserve(abandoned->size() + preserved);
            for (auto& state : listeners_)
                abandoned->push_back(std::move(state));
        }
        listeners_.clear();
        spdlog::error("[bolt] preserved {} listener(s) after acceptStopped timeout", preserved);
    } else {
        listeners_.clear();
    }
}
#endif

void BoltServer::start() {
    if (running_.exchange(true))
        return;
    stop_timed_out_.store(false, std::memory_order_relaxed);

#if defined(_WIN32)
    bool any_thread_started = false;
    size_t registered_callbacks = 0;
    const size_t fail_after_callbacks = start_fail_after_callbacks_for_test_;
    start_fail_after_callbacks_for_test_ = std::numeric_limits<size_t>::max();
    try {
        {
            std::lock_guard<std::mutex> lock(connections_mu_);
            accepting_connections_ = true;
        }
        listeners_.reserve(io_threads_);
        for (size_t i = 0; i < io_threads_; ++i) {
            auto state = std::make_unique<ListenerState>();
            state->evb = std::make_shared<folly::EventBase>();
            state->accept_callback = std::make_unique<ListenerAcceptCallback>(this, state->evb.get());
            listeners_.push_back(std::move(state));
        }
        for (auto& state : listeners_) {
            state->thread = std::thread([evb = state->evb]() { evb->loopForever(); });
            any_thread_started = true;
        }

        // One listener binding explicit IPv4/IPv6 wildcard sockets (Folly's
        // port-only bind resolves concrete interfaces on Windows) and
        // distributing accepted connections round-robin across all workers.
        std::exception_ptr startup_error;
        auto* primary = listeners_.front()->evb.get();
        primary->runInEventBaseThreadAndWait([&]() {
            try {
                auto socket = folly::AsyncServerSocket::newSocket(primary);
                socket->setEnableReuseAddr(false);
                socket->bind(std::vector<folly::IPAddress>{folly::IPAddress("0.0.0.0"), folly::IPAddress("::")},
                             static_cast<uint16_t>(port_));
                socket->listen(128);
                if (fail_after_callbacks == 0)
                    throw std::runtime_error("injected BoltServer start failure before accept callbacks");
                for (auto& state : listeners_) {
                    socket->addAcceptCallback(state->accept_callback.get(), state->evb.get());
                    ++registered_callbacks;
                    if (registered_callbacks == fail_after_callbacks)
                        throw std::runtime_error("injected BoltServer accept callback failure");
                }
                socket->startAccepting();
                listeners_.front()->socket = std::move(socket);
            } catch (...) {
                startup_error = std::current_exception();
            }
        });
        if (startup_error)
            std::rethrow_exception(startup_error);
        spdlog::info("[bolt] listener started on port {} with {} worker eventbase(s)", port_, io_threads_);
    } catch (...) {
        spdlog::error("[bolt] failed to start listener on port {}", port_);
        {
            std::lock_guard<std::mutex> lock(connections_mu_);
            accepting_connections_ = false;
        }
        if (any_thread_started) {
            // If the socket was already installed, stop it before waiting for
            // acceptStopped; normally it was a local and already destroyed by
            // the failed setup block.
            if (!listeners_.empty() && listeners_.front() && listeners_.front()->evb && listeners_.front()->socket) {
                auto* primary = listeners_.front()->evb.get();
                primary->runInEventBaseThreadAndWait([this]() {
                    if (!listeners_.empty() && listeners_.front()->socket)
                        listeners_.front()->socket->stopAccepting();
                });
            }
            // Destroying the partially configured socket queues acceptStopped()
            // on every registered callback's EventBase. Keep the loops running
            // until those callbacks confirm stopped before releasing them;
            // otherwise a queued notification can fire into a freed callback.
            const bool all_accept_stopped = waitForAcceptCallbacksStopped(registered_callbacks);
            stop_timed_out_.store(!all_accept_stopped, std::memory_order_relaxed);
            if (all_accept_stopped)
                releaseListenerResourcesOnPrimary();
            terminateAndJoinListenerThreads();
            preserveOrClearListeners(!all_accept_stopped);
        } else {
            for (auto& state : listeners_) {
                if (!state)
                    continue;
                if (state->socket)
                    state->socket.reset();
                state->accept_callback.reset();
            }
            listeners_.clear();
        }
        running_.store(false);
        throw;
    }
#else
    for (size_t i = 0; i < io_threads_; ++i) {
        auto state = std::make_unique<ListenerState>();
        state->evb = std::make_shared<folly::EventBase>();

        state->socket = folly::AsyncServerSocket::newSocket(state->evb.get());
        state->socket->setReusePortEnabled(true);
        folly::SocketAddress addr;
        addr.setFromLocalPort(port_);
        state->socket->bind(addr);
        state->socket->listen(128);
        state->accept_callback = std::make_unique<ListenerAcceptCallback>(this, state->evb.get());
        state->socket->addAcceptCallback(state->accept_callback.get(), state->evb.get());
        state->socket->startAccepting();

        state->thread = std::thread([evb = state->evb]() { evb->loopForever(); });
        listeners_.push_back(std::move(state));
        spdlog::info("[bolt] listener {} started on port {}", i, port_);
    }
#endif
}

void BoltServer::stop() {
    if (!running_.exchange(false))
        return;

#if defined(_WIN32)
    message_drain_timed_out_.store(false, std::memory_order_relaxed);
    // Atomically stop accepting and snapshot connections: a connection already
    // dispatched to a worker (including one delayed by a timeout) either lands
    // in this snapshot and is closed on its EventBase, or observes
    // accepting_connections_ == false and closes itself on the worker thread.
    std::vector<std::shared_ptr<BoltConnection>> conns;
    {
        std::lock_guard<std::mutex> lock(connections_mu_);
        accepting_connections_ = false;
        conns.assign(active_connections_.begin(), active_connections_.end());
        active_connections_.clear();
    }

    bool all_accept_stopped = true;
    const bool has_primary_listener =
        !listeners_.empty() && listeners_.front() && listeners_.front()->evb && listeners_.front()->socket;
    if (has_primary_listener) {
        auto* primary = listeners_.front()->evb.get();
        primary->runInEventBaseThreadAndWait([this]() {
            if (!listeners_.empty() && listeners_.front()->socket)
                listeners_.front()->socket->stopAccepting();
        });
    }

    // Ask every connection EventBase to close socket / drop queued messages /
    // request cancellation. Posting (not AndWait) keeps the acceptStopped wait
    // after it from being delayed by a slow accept callback on the same loop;
    // we still wait for every posted close below before draining messages.
    std::vector<std::shared_ptr<folly::Baton<>>> close_batons;
    close_batons.reserve(conns.size());
    for (auto& conn : conns) {
        if (!conn)
            continue;
        if (!conn->connection_event_base_) {
            conn->server_ = nullptr;
            continue;
        }
        auto done = std::make_shared<folly::Baton<>>();
        conn->connection_event_base_->runInEventBaseThread([conn, done]() {
            try {
                conn->server_ = nullptr;
                conn->closeConnection();
            } catch (const std::exception& e) {
                spdlog::error("[bolt] closeConnection failed during shutdown: {}", e.what());
            } catch (...) {
                spdlog::error("[bolt] closeConnection failed during shutdown");
            }
            done->post();
        });
        close_batons.push_back(std::move(done));
    }

    if (has_primary_listener) {
        all_accept_stopped = waitForAcceptCallbacksStopped(listeners_.size());
        // Only release callbacks/socket before stopping the loops once every
        // callback reported stopped; a timed-out callback may still be invoked.
        if (all_accept_stopped)
            releaseListenerResourcesOnPrimary();
    }
    stop_timed_out_.store(!all_accept_stopped, std::memory_order_relaxed);

    for (auto& done : close_batons)
        done->wait();

    // Wait for every in-flight message's completion callback to run and finish
    // its cleanup before stopping any EventBase loop. If the initial window
    // expires (for example acceptStopped + a slow compute task both timed out),
    // log and keep the loops alive until the count actually reaches zero rather
    // than leaking completion callbacks on a dead EventBase.
    if (message_drain_tracker_) {
        if (!message_drain_tracker_->waitForZero(message_drain_timeout_)) {
            message_drain_timed_out_.store(true, std::memory_order_relaxed);
            spdlog::error("[bolt] {} in-flight message(s) did not finish within {}ms during shutdown; waiting for "
                          "cleanup",
                          message_drain_tracker_->count(), message_drain_timeout_.count());
            message_drain_tracker_->waitForZero();
        }
    }

    terminateAndJoinListenerThreads();
    preserveOrClearListeners(!all_accept_stopped);
#else
    // Tear down the acceptor while its EventBase is still running. Destroying
    // the AsyncServerSocket after the loop has stopped makes folly's
    // RemoteAcceptor::stop run on a dead loop (observed as a segfault on the
    // early-exit path).
    for (auto& state : listeners_) {
        if (!state->evb || !state->socket)
            continue;
        state->evb->runInEventBaseThreadAndWait([&state]() { state->socket->stopAccepting(); });
        // folly queues `callback->acceptStopped()` from the EventBase thread and
        // does not guarantee ordering against work posted from another thread,
        // so a second AndWait that frees the callback can race with (and run
        // before) that call. Wait for acceptStopped() before destroying anything.
        if (state->accept_callback && !state->accept_callback->stopped().try_wait_for(std::chrono::seconds(5))) {
            spdlog::error("[bolt] acceptStopped() did not fire within 5s for listener");
        }
        state->evb->runInEventBaseThreadAndWait([&state]() {
            state->socket.reset();
            state->accept_callback.reset();
        });
    }
    for (auto& state : listeners_) {
        if (state->evb)
            state->evb->terminateLoopSoon();
    }
    for (auto& state : listeners_) {
        if (state->thread.joinable())
            state->thread.join();
    }
    listeners_.clear();

    std::vector<std::shared_ptr<BoltConnection>> conns;
    {
        std::lock_guard<std::mutex> lock(connections_mu_);
        conns.assign(active_connections_.begin(), active_connections_.end());
        active_connections_.clear();
    }
    for (auto& conn : conns) {
        conn->server_ = nullptr;
        conn->closeConnection();
    }
#endif
}

void BoltServer::handleAccepted(folly::NetworkSocket fd, const folly::SocketAddress& clientAddr,
                                folly::EventBase* evb) noexcept {
    spdlog::info("[bolt] accepted connection from {}", clientAddr.describe());

    auto async_socket = folly::AsyncSocket::newSocket(evb, fd);
    auto conn = std::make_shared<BoltConnection>(std::move(async_socket), service_);
    conn->server_ = this;
#if defined(_WIN32)
    conn->message_drain_tracker_ = message_drain_tracker_;
    conn->message_finished_hook_for_test_ = message_finished_hook_for_test_;
    conn->queued_message_hook_for_test_ = queued_message_hook_for_test_;
    conn->live_connections_counter_ = live_connections_counter_;
    if (conn->live_connections_counter_)
        conn->live_connections_counter_->fetch_add(1, std::memory_order_relaxed);
    conn->session_.setPullStartedHookForTest(pull_started_hook_for_test_);
    conn->session_.setCommitStartedHookForTest(commit_started_hook_for_test_);
#endif
    // Capture the shared counter, not `this`: a late compute completion may
    // still generate a bookmark after the server is stopping or destroyed.
    conn->setBookmarkGenerator(makeBookmarkGenerator());
    conn->setBoltPort(port_);
#if defined(_WIN32)
    if (accepted_connection_hook_for_test_)
        accepted_connection_hook_for_test_();
    bool accepted = false;
    {
        std::lock_guard<std::mutex> lock(connections_mu_);
        if (accepting_connections_) {
            active_connections_.insert(conn);
            accepted = true;
        }
    }
    if (!accepted) {
        // stop() already took its snapshot; close this late connection on the
        // worker EventBase instead of letting it escape or outlive the server.
        conn->server_ = nullptr;
        conn->closeConnection();
        return;
    }
#else
    {
        std::lock_guard<std::mutex> lock(connections_mu_);
        active_connections_.insert(conn);
    }
#endif
    conn->start();
}

void ListenerAcceptCallback::acceptError(const std::exception& ex) noexcept {
    spdlog::error("[bolt] accept error: {}", ex.what());
}

void BoltServer::removeConnection(BoltConnection* conn) {
    std::lock_guard<std::mutex> lock(connections_mu_);
    // Linear search: typical deployment has few connections
    for (auto it = active_connections_.begin(); it != active_connections_.end(); ++it) {
        if (it->get() == conn) {
            active_connections_.erase(it);
            return;
        }
    }
}

} // namespace bolt
} // namespace service
} // namespace eugraph
