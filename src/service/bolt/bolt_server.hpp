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
#include <condition_variable>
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

/// Tracks in-flight Bolt messages across asynchronous compute callbacks.
/// A non-zero count keeps the listener EventBases alive during server stop so
/// completion callbacks can still run and release connection/session state.
class MessageDrainTracker {
public:
    void acquire() {
        std::lock_guard<std::mutex> lock(mu_);
        ++count_;
    }
    void release() {
        std::lock_guard<std::mutex> lock(mu_);
        if (count_ > 0)
            --count_;
        if (count_ == 0)
            cv_.notify_all();
    }
    bool waitForZero(std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lock(mu_);
        return cv_.wait_for(lock, timeout, [this]() { return count_ == 0; });
    }
    void waitForZero() {
        std::unique_lock<std::mutex> lock(mu_);
        cv_.wait(lock, [this]() { return count_ == 0; });
    }
    size_t count() const {
        std::lock_guard<std::mutex> lock(mu_);
        return count_;
    }

private:
    mutable std::mutex mu_;
    std::condition_variable cv_;
    size_t count_ = 0;
};

/// RAII registration for one dispatched message. Moving transfers ownership;
/// destruction releases exactly once on completion/error/unwind.
class PendingMessageGuard {
public:
    explicit PendingMessageGuard(std::shared_ptr<MessageDrainTracker> tracker) : tracker_(std::move(tracker)) {
        if (tracker_)
            tracker_->acquire();
    }
    ~PendingMessageGuard() {
        reset();
    }
    PendingMessageGuard(PendingMessageGuard&& other) noexcept : tracker_(std::move(other.tracker_)) {}
    PendingMessageGuard& operator=(PendingMessageGuard&& other) noexcept {
        if (this != &other) {
            reset();
            tracker_ = std::move(other.tracker_);
        }
        return *this;
    }
    PendingMessageGuard(const PendingMessageGuard&) = delete;
    PendingMessageGuard& operator=(const PendingMessageGuard&) = delete;

private:
    void reset() {
        if (tracker_) {
            tracker_->release();
            tracker_.reset();
        }
    }
    std::shared_ptr<MessageDrainTracker> tracker_;
};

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
    /// Shared lifecycle tracking owned by BoltServer, used to drain message
    /// callbacks during graceful shutdown and expose test observability.
    std::shared_ptr<MessageDrainTracker> message_drain_tracker_;
    std::function<void()> message_finished_hook_for_test_;
    std::function<void()> queued_message_hook_for_test_;
    std::shared_ptr<std::atomic<size_t>> live_connections_counter_;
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
        return stop_timed_out_.load(std::memory_order_relaxed);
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

    /// Test hook forwarded to newly accepted connections' BoltSession::COMMIT.
    void setCommitStartedHookForTest(std::function<void()> hook) {
        commit_started_hook_for_test_ = std::move(hook);
    }

    /// Test hook: shorten the in-flight message drain timeout used by stop().
    void setMessageDrainTimeoutForTest(std::chrono::milliseconds timeout) noexcept {
        message_drain_timeout_ =
            timeout < std::chrono::milliseconds::zero() ? std::chrono::milliseconds::zero() : timeout;
    }

    /// Test hook: invoked once when a dispatched message completes cleanup.
    void setMessageFinishedHookForTest(std::function<void()> hook) {
        message_finished_hook_for_test_ = std::move(hook);
    }

    /// Test hook: invoked when another message is queued behind the in-flight one.
    void setQueuedMessageHookForTest(std::function<void()> hook) {
        queued_message_hook_for_test_ = std::move(hook);
    }

    bool messageDrainTimedOut() const noexcept {
        return message_drain_timed_out_.load(std::memory_order_relaxed);
    }

    size_t pendingMessageCountForTest() const {
        return message_drain_tracker_ ? message_drain_tracker_->count() : 0;
    }

    size_t liveConnectionCountForTest() const {
        return live_connections_counter_ ? live_connections_counter_->load(std::memory_order_relaxed) : 0;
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
        return bookmark_counter_->fetch_add(1) + 1;
    }

    /// Returns a generator sharing the same atomic bookmark state as
    /// nextBookmark(); safe to call after this server is destroyed.
    std::function<uint64_t()> makeBookmarkGenerator() const {
        auto counter = bookmark_counter_;
        return [counter]() { return counter->fetch_add(1) + 1; };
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
    std::atomic<bool> stop_timed_out_{false};
    std::shared_ptr<std::atomic<uint64_t>> bookmark_counter_{std::make_shared<std::atomic<uint64_t>>(0)};
    OriginValidator origin_validator_;

    std::mutex connections_mu_;
    std::unordered_set<std::shared_ptr<BoltConnection>> active_connections_;
#if defined(_WIN32)
    std::shared_ptr<MessageDrainTracker> message_drain_tracker_;
    std::shared_ptr<std::atomic<size_t>> live_connections_counter_;
    std::chrono::milliseconds message_drain_timeout_{5000};
    std::atomic<bool> message_drain_timed_out_{false};
    bool accepting_connections_ = false;
    size_t start_fail_after_callbacks_for_test_ = std::numeric_limits<size_t>::max();
    std::function<void()> accepted_connection_hook_for_test_;
    std::function<void()> pull_started_hook_for_test_;
    std::function<void()> commit_started_hook_for_test_;
    std::function<void()> message_finished_hook_for_test_;
    std::function<void()> queued_message_hook_for_test_;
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
