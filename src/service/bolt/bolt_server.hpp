#pragma once

#include "service/bolt/bolt_session.hpp"
#include "service/graph_service.hpp"

#include <folly/io/IOBuf.h>
#include <folly/io/async/AsyncServerSocket.h>
#include <folly/io/async/AsyncSocket.h>
#include <folly/io/async/EventBaseManager.h>
#include <folly/synchronization/Baton.h>

#include <atomic>
#include <chrono>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

namespace eugraph {
namespace service {
namespace bolt {

class BoltServer;
struct ListenerState;

/// Manages per-connection Bolt protocol state and I/O.
/// Each connection gets one BoltConnection.
class BoltConnection : public folly::AsyncReader::ReadCallback,
                       public folly::AsyncWriter::WriteCallback,
                       public std::enable_shared_from_this<BoltConnection> {
    friend class BoltServer;

public:
    BoltConnection(folly::AsyncSocket::UniquePtr socket, service::GraphService& service);
    ~BoltConnection() override;

    void start();
    void setBookmarkGenerator(std::function<uint64_t()> fn);
    void setBoltPort(uint16_t port);

    // ReadCallback
    void getReadBuffer(void** buf, size_t* len) override;
    void readDataAvailable(size_t len) noexcept override;
    void readEOF() noexcept override;
    void readErr(const folly::AsyncSocketException& ex) noexcept override;

    // WriteCallback
    void writeSuccess() noexcept override;
    void writeErr(size_t bytesWritten, const folly::AsyncSocketException& ex) noexcept override;

private:
    void processHandshake();
    void processMessage();
    void dispatchMessage(std::vector<uint8_t> message);
    void finishMessage(std::vector<uint8_t> response);
    void sendResponse(std::vector<uint8_t> data);
    void closeConnection();

    enum class Phase {
        HANDSHAKE,
        MESSAGES,
        CLOSED
    };

    /// Transport-layer protocol detected on this connection.
    enum class Transport {
        DETECTING,    // Peeking first bytes to determine protocol
        BOLT_RAW,     // Traditional raw TCP Bolt (handshake magic + chunked transfer)
        WS_HANDSHAKE, // Reading WebSocket HTTP upgrade request
        WS_FRAMED,    // WebSocket connected; reading/writing frames
    };

    // Transport detection / handshake (called from readDataAvailable)
    void detectProtocol();
    void processWsHandshake();
    void processWsFrame();

    folly::AsyncSocket::UniquePtr socket_;
#if defined(_WIN32)
    folly::EventBase* connection_event_base_ = nullptr;
#endif
    service::GraphService& service_;
    BoltSession session_;
    /// Set once the socket goes away; shared with the session so a running PULL
    /// can abandon a result the client will never read.
    std::shared_ptr<std::atomic<bool>> closed_;
    BoltServer* server_ = nullptr; // for removing self from active set

    Transport transport_ = Transport::DETECTING;
    Phase phase_ = Phase::HANDSHAKE;
    std::unique_ptr<folly::IOBuf> read_buf_;
    std::unique_ptr<folly::IOBuf> write_buf_;
    bool writing_ = false;
    bool close_after_write_ = false;
    std::vector<uint8_t> message_accumulator_;

    // Messages are decoded on the socket EventBase. Query processing is
    // suspended via coroutines, so keep a FIFO of decoded messages and run
    // one BoltSession coroutine at a time per connection.
    std::deque<std::vector<uint8_t>> pending_messages_;
    bool message_processing_ = false;
#if defined(_WIN32)
    /// Shared in-flight message counter owned by BoltServer, used to drain
    /// message callbacks during graceful shutdown.
    std::shared_ptr<std::atomic<size_t>> pending_messages_counter_;
#endif
};

/// Bolt protocol TCP server.
/// Listens on the given port and accepts Neo4j driver connections.
class BoltServer {
public:
    BoltServer(service::GraphService& service, uint16_t port, size_t io_threads = 1,
               std::chrono::milliseconds accept_stopped_timeout = std::chrono::milliseconds{5000});
    ~BoltServer();

    BoltServer(const BoltServer&) = delete;
    BoltServer& operator=(const BoltServer&) = delete;

    /// Start the Bolt server. Non-blocking: starts a background EventBase thread.
    void start();

    /// Stop the Bolt server and wait for the thread to exit.
    void stop();

    uint16_t port() const {
        return port_;
    }

    /// True when the last stop() timed out waiting for acceptStopped() on
    /// Windows; the affected listener state is deliberately retained.
    bool stopTimedOut() const noexcept {
        return stop_timed_out_;
    }

    /// Test hook: delay acceptStopped() notification so the stop() timeout
    /// path can be exercised deterministically.
    void setAcceptStoppedDelayForTest(std::chrono::milliseconds delay) noexcept {
        accept_stopped_delay_ = delay < std::chrono::milliseconds::zero() ? std::chrono::milliseconds::zero() : delay;
    }

#if defined(_WIN32)
    /// Test hook: throw after the given number of accept callbacks have been
    /// registered (0 fails before registering any) and before startAccepting().
    void setStartFailureAfterAcceptCallbacksForTest(size_t count) noexcept {
        start_fail_after_callbacks_for_test_ = count;
    }

    /// Test hook: invoked in handleAccepted() before registering the connection,
    /// so a test can hold a dispatched accept across stop()'s snapshot.
    void setAcceptedConnectionHookForTest(std::function<void()> hook) {
        accepted_connection_hook_for_test_ = std::move(hook);
    }

    /// Test hook forwarded to newly accepted connections' BoltSession::PULL.
    void setPullStartedHookForTest(std::function<void()> hook) {
        pull_started_hook_for_test_ = std::move(hook);
    }

    bool isAcceptingConnectionsForTest() {
        std::lock_guard<std::mutex> lock(connections_mu_);
        return accepting_connections_;
    }

    size_t activeConnectionCountForTest() {
        std::lock_guard<std::mutex> lock(connections_mu_);
        return active_connections_.size();
    }
#endif

    void removeConnection(BoltConnection* conn);

    uint64_t nextBookmark() {
        return bookmark_counter_.fetch_add(1) + 1;
    }

    /// Validator for browser WebSocket Origins. An empty validator accepts all
    /// origins (the historical behaviour); eugraph-server installs a loopback +
    /// explicit allow-list policy.
    using OriginValidator = std::function<bool(std::string_view)>;
    void setOriginValidator(OriginValidator validator) {
        origin_validator_ = std::move(validator);
    }
    bool originAllowed(std::string_view origin) const {
        return !origin_validator_ || origin_validator_(origin);
    }

private:
    friend class ListenerAcceptCallback;

    void handleAccepted(folly::NetworkSocket fd, const folly::SocketAddress& clientAddr,
                        folly::EventBase* evb) noexcept;

#if defined(_WIN32)
    bool waitForAcceptCallbacksStopped(size_t callback_count);
    void releaseListenerResourcesOnPrimary();
    void terminateAndJoinListenerThreads();
    void preserveOrClearListeners(bool preserve_on_timeout);
#endif

    service::GraphService& service_;
    uint16_t port_;
    size_t io_threads_ = 1;
    std::chrono::milliseconds accept_stopped_timeout_{5000};
    std::chrono::milliseconds accept_stopped_delay_{0};

    std::vector<std::unique_ptr<ListenerState>> listeners_;
    std::atomic<bool> running_{false};
    bool stop_timed_out_ = false;
    std::atomic<uint64_t> bookmark_counter_{0};
    OriginValidator origin_validator_;

    std::mutex connections_mu_;
    std::unordered_set<std::shared_ptr<BoltConnection>> active_connections_;
#if defined(_WIN32)
    std::shared_ptr<std::atomic<size_t>> pending_messages_counter_;
    bool accepting_connections_ = false;
    size_t start_fail_after_callbacks_for_test_ = std::numeric_limits<size_t>::max();
    std::function<void()> accepted_connection_hook_for_test_;
    std::function<void()> pull_started_hook_for_test_;
#endif
};

class ListenerAcceptCallback : public folly::AsyncServerSocket::AcceptCallback {
public:
    ListenerAcceptCallback(BoltServer* server, folly::EventBase* evb) : server_(server), evb_(evb) {}

    void connectionAccepted(folly::NetworkSocket fd, const folly::SocketAddress& clientAddr,
                            AcceptInfo /*info*/) noexcept override {
        server_->handleAccepted(fd, clientAddr, evb_);
    }
    void acceptError(const std::exception& ex) noexcept override;
    void acceptStopped() noexcept override {
        if (server_ != nullptr && server_->accept_stopped_delay_.count() > 0)
            std::this_thread::sleep_for(server_->accept_stopped_delay_);
        stopped_.post();
    }

    /// Signalled once folly has finished the accept callback teardown.
    folly::Baton<>& stopped() noexcept {
        return stopped_;
    }

private:
    BoltServer* server_;
    folly::EventBase* evb_;
    folly::Baton<> stopped_;
};

} // namespace bolt
} // namespace service
} // namespace eugraph
