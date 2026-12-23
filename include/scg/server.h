#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <condition_variable>
#include <map>
#include <vector>
#include <array>
#include <thread>
#include <chrono>
#include <atomic>
#include <exception>
#include <stdexcept>
#include <string>
#include <system_error>
#include <unordered_map>
#include <utility>

#ifndef SCG_MINIMAL_INCLUDES
// Kept for source compatibility with code relying on the transitive include;
// define SCG_MINIMAL_INCLUDES to skip it (saves ~0.5 s per translation unit).
#ifndef ASIO_STANDALONE
#define ASIO_STANDALONE
#endif
#include <asio.hpp>
#endif

#include "scg/error.h"
#include "scg/serialize.h"
#include "scg/reader.h"
#include "scg/writer.h"
#include "scg/const.h"
#include "scg/context.h"
#include "scg/logger.h"
#include "scg/middleware.h"
#include "scg/transport.h"
#include "scg/stream.h"
#include "scg/worker_pool.h"

namespace scg {
namespace rpc {

// Message to be processed by the server
struct PendingMessage {
	std::shared_ptr<Connection> connection;
	std::vector<uint8_t> data;
};

// Handler function type for unary services
using ServiceHandler = std::function<std::vector<uint8_t>(
	const context::Context& ctx,
	const std::vector<middleware::Middleware>& middleware,
	uint64_t requestID,
	serialize::Reader& reader)>;

// Handler function type for streaming services. Runs on its own thread and may
// block in stream->recv().
using StreamHandler = std::function<error::Error(
	const context::Context& ctx,
	std::shared_ptr<ServerStream> stream,
	uint64_t methodID)>;

// Zero-size sentinel passed through the middleware chain on stream OPEN so that
// message-oriented middleware (e.g. auth) can gate the stream from its metadata.
struct EmptyStreamMessage : public scg::type::Message {
	std::vector<uint8_t> toJSON() const override { return {}; }
	void fromJSON(const std::vector<uint8_t>&) override {}
	std::vector<uint8_t> toBytes() const override { return {}; }
	scg::error::Error fromBytes(const std::vector<uint8_t>&) override { return nullptr; }
	scg::error::Error fromBytes(const uint8_t*, uint32_t) override { return nullptr; }
};

// Server configuration
struct ServerConfig {
	std::shared_ptr<ServerTransport> transport;
	std::function<void(const error::Error&)> errorHandler;
	// streamRecvBufferSize and streamRecvBufferBytes bound each stream's inbound
	// queue, in messages (0 = 1024) and in bytes (0 = 64 MiB). A stream whose
	// handler falls that far behind is ended with an error.
	size_t streamRecvBufferSize = 0;
	size_t streamRecvBufferBytes = 0;
	// maxConcurrentStreams caps the streams per connection (0 = unlimited). A
	// stream counts until its handler returns, even if the client has already
	// cancelled it, so the cap bounds the handler threads of a connection.
	size_t maxConcurrentStreams = 0;
	// keepaliveInterval, if > 0, enables server-initiated connection keepalive: a
	// PING is sent after this much idle time. keepaliveTimeout is the max idle
	// time before a connection is declared dead and closed (defaults to
	// 2*keepaliveInterval; a value not greater than keepaliveInterval is raised
	// to 2*keepaliveInterval, as in the Go server). This
	// detects a client that vanished without a clean close (e.g. a dropped mobile
	// connection) and prevents leaked stream-handler threads and connection
	// objects.
	std::chrono::milliseconds keepaliveInterval{0};
	std::chrono::milliseconds keepaliveTimeout{0};
	// maxPendingRequests / maxPendingRequestBytes bound the unary requests that
	// are queued or running on the worker pool (0 = unlimited). A request over
	// either bound is answered immediately with a "server overloaded" error
	// instead of queueing without limit. The defaults are far above normal
	// concurrency; the byte bound is 8x the default maximum frame size.
	size_t maxPendingRequests = 10000;
	size_t maxPendingRequestBytes = size_t(256) << 20;
	// workerThreads sizes the unary worker pool (0 = hardware concurrency, at
	// least 1).
	size_t workerThreads = 0;
	// allowSchemaMismatch serves calls from clients that were generated from
	// different definitions of the method's messages, instead of rejecting them.
	// The encoding does not describe itself, so this only works for changes both
	// sides happen to read the same way, such as renaming a field; anything else
	// is misread, usually without an error.
	bool allowSchemaMismatch = false;
};

// respondWithError creates an error response. code (0 = none) identifies a
// rejection made by the server itself.
inline std::vector<uint8_t> respondWithError(uint64_t requestID, const error::Error& err, uint8_t code = 0)
{
	using scg::serialize::bit_size; // ADL trickery

	std::string errMsg = err ? err.message() : "Unknown error";

	uint32_t bitSize =
		bit_size(RESPONSE_PREFIX) +
		bit_size(requestID) +
		bit_size(ERROR_RESPONSE) +
		bit_size(errMsg);
	if (code != 0) {
		bitSize += bit_size(code);
	}

	serialize::Writer writer(serialize::bits_to_bytes(bitSize));
	writer.write(RESPONSE_PREFIX);
	writer.write(requestID);
	writer.write(ERROR_RESPONSE);
	writer.write(errMsg);
	if (code != 0) {
		writer.write(code);
	}

	return std::move(writer).take();
}

// checkSchema returns an error if ctx, the context of a call to method that has
// just arrived, says that the client was generated from different definitions of
// the messages the method exchanges. Generated code calls it before it decodes
// any of them, and rejects the call with ERROR_CODE_SCHEMA_MISMATCH; schema is
// the fingerprint it was generated with.
inline error::Error checkSchema(const context::Context& ctx, const char* method, uint64_t schema)
{
	if (ctx.schema() == 0 || ctx.schema() == schema) {
		return nullptr;
	}
	return error::Error(std::string("schema mismatch: the client and the server were generated from different definitions of ") + method);
}

// Server group for organizing services and middleware
class ServerGroup {
public:
	ServerGroup() = default;

	void registerService(uint64_t serviceID, ServiceHandler handler)
	{
		services_[serviceID] = handler;
	}

	void addMiddleware(middleware::Middleware m)
	{
		middleware_.push_back(m);
	}

	ServiceHandler getService(uint64_t serviceID) const
	{
		auto it = services_.find(serviceID);
		if (it != services_.end()) {
			return it->second;
		}
		return nullptr;
	}

	const std::vector<middleware::Middleware>& middleware() const
	{
		return middleware_;
	}

	void setParent(std::shared_ptr<ServerGroup> parent)
	{
		parent_ = parent;
	}

	std::shared_ptr<ServerGroup> parent() const
	{
		return parent_.lock();
	}

	void addChild(std::shared_ptr<ServerGroup> child)
	{
		children_.push_back(child);
	}

private:
	std::map<uint64_t, ServiceHandler> services_;
	std::vector<middleware::Middleware> middleware_;
	std::weak_ptr<ServerGroup> parent_;
	std::vector<std::shared_ptr<ServerGroup>> children_;
};

// Main server class
class Server {
public:
	Server(const ServerConfig& config)
		: config_(config)
		, transport_(config.transport)
		, running_(false)
		, nextConnectionID_(1)
		, workers_(workerCount(config), [this](UnaryRequest& req) { handleUnary(req); })
	{
		rootGroup_ = std::make_shared<ServerGroup>();
		activeGroup_ = rootGroup_;
	}

	~Server()
	{
		shutdown();
		// Every handler has finished; join the (now idle) worker threads before
		// any member they could touch is destroyed.
		workers_.join();
	}

	// Start the server in a background thread (non-blocking)
	error::Error start()
	{
		auto err = initialize();
		if (err) {
			return err;
		}

		// Start transport thread
		transportThread_ = std::thread([this]() {
			transport_->runEventLoop();
		});

		// Start the server-initiated keepalive scanner if configured.
		if (config_.keepaliveInterval.count() > 0) {
			keepaliveThread_ = std::thread([this]() {
				keepaliveLoop();
			});
		}

		return nullptr;
	}

	// shutdown stops the server:
	//  1. stops accepting and closes every connection (peers see the close
	//     promptly, so their in-flight calls fail fast instead of hanging);
	//  2. fails every live stream and waits for the stream handlers to return;
	//  3. waits for unary handlers that already started to return (their
	//     responses can no longer be delivered). Requests still queued on the
	//     worker pool never reach their handler: they are answered with a
	//     "server shutting down" error.
	// When it returns no handler is running, so service implementations may be
	// destroyed. Calling it from inside a handler is supported: that handler is
	// not waited for, and if another shutdown is already in progress the call
	// returns immediately instead of waiting (which could deadlock, since the
	// other shutdown waits for this handler).
	error::Error shutdown()
	{
		std::unique_lock<std::mutex> shutdownLock(shutdownMu_, std::defer_lock);
		if (currentHandlerKind() != HandlerKind::None) {
			if (!shutdownLock.try_lock()) {
				// Another shutdown is in progress and waits for this handler.
				// Make sure no new work starts, then let the handler finish.
				std::lock_guard<std::mutex> lock(keepaliveMu_);
				running_ = false;
				return nullptr;
			}
		} else {
			shutdownLock.lock();
		}

		bool wasRunning = false;
		{
			std::lock_guard<std::mutex> lock(keepaliveMu_);
			wasRunning = running_.exchange(false);
		}
		keepaliveCv_.notify_all();
		joinUnlessSelf(keepaliveThread_);

		// Stop the transport: closes the listener and every connection.
		if (wasRunning && transport_) {
			transport_->stop();
		}
		joinUnlessSelf(transportThread_);

		// Fail all live streams so their handler threads unblock and exit, then
		// wait for every (detached) handler to finish before tearing down state.
		std::vector<std::shared_ptr<ServerStream>> streams;
		{
			std::lock_guard<std::mutex> lock(mu_);
			for (auto& cp : connections_) {
				std::lock_guard<std::mutex> connLock(cp.second->mu);
				for (auto& sp : cp.second->streams) {
					streams.push_back(sp.second);
				}
				cp.second->streams.clear();
			}
		}
		for (auto& stream : streams) {
			stream->die(error::Error("server shutting down"));
		}
		streams.clear();

		{
			std::unique_lock<std::mutex> lock(mu_);
			int selfStream = currentHandlerKind() == HandlerKind::Stream ? 1 : 0;
			size_t selfUnary = currentHandlerKind() == HandlerKind::Unary ? 1 : 0;
			handlersDone_.wait(lock, [this, selfStream, selfUnary]() {
				return activeStreamHandlers_ <= selfStream && runningUnary_ <= selfUnary;
			});
			connections_.clear();
		}

		return nullptr;
	}

	// Check if server is running
	bool isRunning() const
	{
		return running_;
	}

	// Register a service with the server
	void registerService(uint64_t serviceID, const std::string& serviceName, ServiceHandler handler)
	{
		(void)serviceName; // informational
		std::lock_guard<std::mutex> lock(mu_);

		if (groupByServiceID_.find(serviceID) != groupByServiceID_.end()) {
			throw std::runtime_error("Service with id " + std::to_string(serviceID) + " already registered");
		}

		if (activeGroup_) {
			activeGroup_->registerService(serviceID, handler);
			groupByServiceID_[serviceID] = activeGroup_;
		}
		registry_.store(nullptr, std::memory_order_release);
	}

	// Register a streaming handler for a service. The service must also be
	// registered via registerService (for group/middleware lookup).
	void registerStreamService(uint64_t serviceID, StreamHandler handler)
	{
		std::lock_guard<std::mutex> lock(mu_);
		streamServices_[serviceID] = handler;
		registry_.store(nullptr, std::memory_order_release);
	}

	// Add middleware to the current group
	void addMiddleware(middleware::Middleware m)
	{
		std::lock_guard<std::mutex> lock(mu_);
		if (activeGroup_) {
			activeGroup_->addMiddleware(m);
		}
		registry_.store(nullptr, std::memory_order_release);
	}

	// Create a new service group. Registrations made inside fn belong to it;
	// the previous group is restored afterwards even if fn throws.
	void group(std::function<void(Server*)> fn)
	{
		std::shared_ptr<ServerGroup> newGroup;
		std::shared_ptr<ServerGroup> prevGroup;
		{
			std::lock_guard<std::mutex> lock(mu_);
			newGroup = std::make_shared<ServerGroup>();
			newGroup->setParent(activeGroup_);
			if (activeGroup_) {
				activeGroup_->addChild(newGroup);
			}
			prevGroup = activeGroup_;
			activeGroup_ = newGroup;
			ownedGroups_.push_back(newGroup);
		}

		struct Restore {
			Server* server;
			std::shared_ptr<ServerGroup> prev;
			~Restore()
			{
				std::lock_guard<std::mutex> lock(server->mu_);
				server->activeGroup_ = prev;
			}
		} restore{this, prevGroup};

		fn(this); // called without mu_ held: it registers services
	}

private:
	enum class HandlerKind { None, Unary, Stream };

	// ServiceEntry is a snapshot of everything needed to dispatch one service:
	// its handlers and its fully resolved (root-to-leaf) middleware chain.
	struct ServiceEntry {
		ServiceHandler handler;
		StreamHandler streamHandler;
		std::vector<middleware::Middleware> middleware;
	};
	using Registry = std::map<uint64_t, ServiceEntry>;

	// ConnState is the per-connection state. The connection's message handler
	// holds it weakly, as it holds the connection. mu may be locked with the
	// server's mu_ held, but not the other way round.
	struct ConnState {
		explicit ConnState(std::shared_ptr<Connection> c)
			: conn(std::move(c))
			, lastActivityNs(steadyNowNs())
		{
		}

		const std::shared_ptr<Connection> conn;
		// Atomic so the hot inbound-frame path records liveness without a lock.
		std::atomic<int64_t> lastActivityNs;

		std::mutex mu;
		bool closed = false; // the connection has closed or failed
		std::unordered_map<uint64_t, std::shared_ptr<ServerStream>> streams;
		// Stream handlers still running. This can exceed streams.size(): a stream
		// the client cancelled is deregistered at once, while its handler runs
		// until it notices.
		size_t streamHandlers = 0;
		// The cancel flags of the unary requests queued or running, by id.
		std::unordered_map<uint64_t, std::shared_ptr<std::atomic<bool>>> requests;
	};
	using ConnPtr = std::shared_ptr<ConnState>;

	// UnaryRequest is an admitted request whose header has been read.
	struct UnaryRequest {
		ConnPtr state;
		uint64_t id = 0;
		context::Context ctx;
		std::shared_ptr<std::atomic<bool>> cancelled;
		serialize::Reader reader{std::vector<uint8_t>()}; // positioned at the service id
		size_t frameBytes = 0;
	};

	static size_t workerCount(const ServerConfig& config)
	{
		if (config.workerThreads > 0) {
			return config.workerThreads;
		}
		unsigned hc = std::thread::hardware_concurrency();
		return hc > 0 ? hc : 1;
	}

	static int64_t steadyNowNs()
	{
		return std::chrono::duration_cast<std::chrono::nanoseconds>(
			std::chrono::steady_clock::now().time_since_epoch()).count();
	}

	static HandlerKind& handlerKindSlot()
	{
		static thread_local HandlerKind kind = HandlerKind::None;
		return kind;
	}

	static HandlerKind currentHandlerKind()
	{
		return handlerKindSlot();
	}

	struct HandlerScope {
		explicit HandlerScope(HandlerKind kind) : prev(handlerKindSlot()) { handlerKindSlot() = kind; }
		~HandlerScope() { handlerKindSlot() = prev; }
		HandlerKind prev;
	};

	static void joinUnlessSelf(std::thread& t)
	{
		if (t.joinable() && t.get_id() != std::this_thread::get_id()) {
			t.join();
		}
	}

	// registry returns the current dispatch snapshot, rebuilding it after a
	// registration change. Snapshots stay valid for the life of the server, so
	// requests can use them without a lock or reference count; registrations are
	// few, so keeping the replaced ones costs little.
	const Registry& registry()
	{
		if (auto current = registry_.load(std::memory_order_acquire)) {
			return *current;
		}
		std::lock_guard<std::mutex> lock(mu_);
		return registryLocked();
	}

	const Registry& registryLocked()
	{
		if (auto current = registry_.load(std::memory_order_acquire)) {
			return *current;
		}
		auto reg = std::make_unique<Registry>();
		for (auto& pair : groupByServiceID_) {
			ServiceEntry entry;
			entry.handler = pair.second->getService(pair.first);
			entry.middleware = getMiddlewareStack(pair.first);
			(*reg)[pair.first] = std::move(entry);
		}
		for (auto& pair : streamServices_) {
			auto& entry = (*reg)[pair.first];
			entry.streamHandler = pair.second;
			if (groupByServiceID_.find(pair.first) != groupByServiceID_.end()) {
				entry.middleware = getMiddlewareStack(pair.first);
			}
		}
		const Registry& current = *reg;
		registries_.push_back(std::move(reg));
		registry_.store(&current, std::memory_order_release);
		return current;
	}

	// Start the server (internal helper)
	error::Error initialize()
	{
		std::lock_guard<std::mutex> lock(mu_);

		if (running_) {
			return error::Error("Server is already running");
		}

		if (!transport_) {
			return error::Error("No transport configured");
		}

		// The previous run's threads must be gone before restarting.
		joinUnlessSelf(transportThread_);
		joinUnlessSelf(keepaliveThread_);

		registryLocked();

		transport_->setOnConnection([this](std::shared_ptr<Connection> conn) {
			handleNewConnection(conn);
		});

		auto err = transport_->startListening();
		if (err) {
			return err;
		}

		{
			std::lock_guard<std::mutex> kaLock(keepaliveMu_);
			running_ = true;
		}
		return nullptr;
	}

	// Handle new connection (on the transport I/O thread)
	void handleNewConnection(std::shared_ptr<Connection> conn)
	{
		if (!running_) {
			conn->close();
			return;
		}

		uint64_t connID = nextConnectionID_++;
		auto state = std::make_shared<ConnState>(conn);

		// Store the connection first
		{
			std::lock_guard<std::mutex> lock(mu_);
			connections_[connID] = state;
		}

		conn->setCloseHandler([this, connID]() {
			onConnectionClose(connID);
		});

		conn->setFailHandler([this, connID](const error::Error& err) {
			onConnectionFail(connID, err);
		});

		// Installed last: this starts the read loop. Stream frames are routed
		// inline on the I/O thread to preserve per-stream order; unary requests
		// are dispatched to the worker pool so the io thread stays free to read
		// more frames and handlers may block without stalling the loop.
		std::weak_ptr<ConnState> weak = state;
		conn->setOwnedMessageHandler([this, weak](std::vector<uint8_t>&& data) {
			auto state = weak.lock();
			if (!running_ || !state) {
				return;
			}

			// Record liveness for the keepalive scanner: any inbound frame
			// (including a client's PONG reply) keeps the connection alive.
			state->lastActivityNs.store(steadyNowNs(), std::memory_order_relaxed);

			// Nothing may escape into the transport's event loop.
			try {
				onFrame(state, std::move(data));
			} catch (const std::exception& e) {
				handleError(error::Error(std::string("Error handling frame: ") + e.what()));
			} catch (...) {
				handleError(error::Error("Error handling frame: unknown exception"));
			}
		});
	}

	// onFrame dispatches one inbound frame (on the I/O thread).
	void onFrame(const ConnPtr& state, std::vector<uint8_t>&& data)
	{
		size_t frameBytes = data.size();
		serialize::Reader reader(std::move(data));
		std::array<uint8_t, 16> prefix;
		if (serialize::deserialize(prefix, reader)) {
			return;
		}

		if (prefix == STREAM_PREFIX) {
			handleStreamFrame(state, reader);
			return;
		}

		if (prefix != REQUEST_PREFIX) {
			handleError(error::Error("Unexpected prefix"));
			return;
		}

		// The header is read here rather than on a worker so that a cancellation,
		// which this thread reads later, always finds its request, and so that the
		// time a request spends queued counts towards its deadline.
		UnaryRequest req;
		if (deserialize(req.ctx, reader) || serialize::deserialize(req.id, reader)) {
			handleError(error::Error("Malformed request header"));
			return;
		}
		if (config_.allowSchemaMismatch) {
			req.ctx.clearSchema();
		}
		if (!admitUnary(frameBytes)) {
			state->conn->sendOwned(respondWithError(req.id, error::Error("server overloaded"), ERROR_CODE_SERVER_BUSY));
			handleError(error::Error("server overloaded: rejected unary request"));
			return;
		}
		uint64_t id = req.id;
		auto cancelled = std::make_shared<std::atomic<bool>>(false);
		try {
			req.state = state;
			req.cancelled = cancelled;
			req.ctx.setCancelFlag(cancelled);
			req.reader = std::move(reader);
			req.frameBytes = frameBytes;
			{
				std::lock_guard<std::mutex> lock(state->mu);
				state->requests[id] = cancelled;
			}
			workers_.post(std::move(req));
		} catch (...) {
			forgetRequest(*state, id, cancelled);
			releaseUnary(frameBytes);
			throw;
		}
	}

	// admitUnary reserves a pending-request slot (queued or running); false
	// means overloaded. One request is always admitted when none is pending.
	bool admitUnary(size_t bytes)
	{
		size_t pending = pendingUnary_.fetch_add(1);
		size_t pendingBytes = pendingUnaryBytes_.fetch_add(bytes);
		if (pending > 0 &&
			((config_.maxPendingRequests > 0 && pending >= config_.maxPendingRequests) ||
			 (config_.maxPendingRequestBytes > 0 && pendingBytes + bytes > config_.maxPendingRequestBytes))) {
			releaseUnary(bytes);
			return false;
		}
		return true;
	}

	void releaseUnary(size_t bytes)
	{
		pendingUnary_.fetch_sub(1);
		pendingUnaryBytes_.fetch_sub(bytes);
	}

	// beginUnary marks a dequeued request as started, unless the server is
	// shutting down (then the request must not reach its handler). shutdown()
	// clears running_ and then waits for runningUnary_, while this does the
	// reverse, so (both being sequentially consistent) a request either starts
	// before shutdown waits for it or never starts.
	bool beginUnary()
	{
		runningUnary_.fetch_add(1);
		if (running_) {
			return true;
		}
		endUnary();
		return false;
	}

	void endUnary()
	{
		runningUnary_.fetch_sub(1);
		if (!running_) { // shutdown() may be waiting
			std::lock_guard<std::mutex> lock(mu_);
			handlersDone_.notify_all();
		}
	}

	// forgetRequest drops a request's cancel flag, leaving the entry alone if the
	// client reused the id for another request.
	static void forgetRequest(ConnState& state, uint64_t id, const std::shared_ptr<std::atomic<bool>>& cancelled)
	{
		std::lock_guard<std::mutex> lock(state.mu);
		auto it = state.requests.find(id);
		if (it != state.requests.end() && it->second == cancelled) {
			state.requests.erase(it);
		}
	}

	// Called when a connection closes
	void onConnectionClose(uint64_t connID)
	{
		endConnection(connID, error::Error("connection closed"));
	}

	// Called when a connection fails
	void onConnectionFail(uint64_t connID, const error::Error& err)
	{
		endConnection(connID, error::Error("connection failed: " + err.message()));

		// User callback: never invoked with mu_ held.
		handleError(err);
	}

	// endConnection forgets a connection, failing its streams and flagging its
	// requests as cancelled.
	void endConnection(uint64_t connID, const error::Error& err)
	{
		ConnPtr state;
		{
			std::lock_guard<std::mutex> lock(mu_);
			auto it = connections_.find(connID);
			if (it == connections_.end()) {
				return;
			}
			state = std::move(it->second);
			connections_.erase(it);
		}
		decltype(state->streams) streams;
		{
			std::lock_guard<std::mutex> lock(state->mu);
			state->closed = true;
			streams.swap(state->streams);
			for (auto& pair : state->requests) {
				pair.second->store(true, std::memory_order_relaxed);
			}
		}
		for (auto& pair : streams) {
			pair.second->die(err);
		}
	}

	// keepaliveLoop periodically scans connections: it PINGs an idle connection
	// and closes one that has been silent past the timeout. The peer (Go or C++
	// client) auto-replies PONG, which records activity. Closing the connection
	// triggers its close handler, which fails the connection's streams so their
	// handler threads unblock and exit — preventing the dead-client leak. Mirrors
	// the Go server keepalive and the C++ client keepalive thread.
	void keepaliveLoop()
	{
		auto interval = config_.keepaliveInterval;
		// As in the Go server: a timeout not greater than the interval (or
		// unset) is raised to twice the interval.
		auto timeout = config_.keepaliveTimeout > interval
			? config_.keepaliveTimeout
			: interval * 2;
		int64_t intervalNs = std::chrono::duration_cast<std::chrono::nanoseconds>(interval).count();
		int64_t timeoutNs = std::chrono::duration_cast<std::chrono::nanoseconds>(timeout).count();

		while (true) {
			{
				std::unique_lock<std::mutex> lock(keepaliveMu_);
				keepaliveCv_.wait_for(lock, interval, [this]() { return !running_; });
				if (!running_) {
					return;
				}
			}

			// Snapshot the connections, then act — send/close outside any lock
			// (close() re-enters via the connection's close handler).
			std::vector<ConnPtr> conns;
			{
				std::lock_guard<std::mutex> lock(mu_);
				for (auto& pair : connections_) {
					conns.push_back(pair.second);
				}
			}

			int64_t now = steadyNowNs();
			for (auto& state : conns) {
				int64_t idle = now - state->lastActivityNs.load(std::memory_order_relaxed);
				if (idle > timeoutNs) {
					state->conn->close();
				} else if (idle >= intervalNs / 2) { // see Client::keepaliveLoop
					state->conn->sendOwned(serializeStreamControl(STREAM_FRAME_PING));
				}
			}
		}
	}

	// removeStreamLocked deregisters a stream (with state.mu held). It leaves the
	// entry alone if the id now belongs to another stream: a client may reuse the
	// id of a stream it cancelled while that stream's handler is still running.
	static void removeStreamLocked(ConnState& state, const std::shared_ptr<ServerStream>& stream)
	{
		auto it = state.streams.find(stream->streamID());
		if (it != state.streams.end() && it->second == stream) {
			state.streams.erase(it);
		}
	}

	// handleStreamFrame routes one inbound stream frame. OPEN spawns a handler
	// thread; MSG/HALF_CLOSE/CLOSE are delivered to the existing stream. Runs on
	// the transport I/O thread.
	void handleStreamFrame(const ConnPtr& state, serialize::Reader& reader)
	{
		uint64_t streamID = 0;
		if (serialize::deserialize(streamID, reader)) {
			return;
		}
		uint8_t frameKind = 0;
		if (serialize::deserialize(frameKind, reader)) {
			return;
		}

		// Connection-level keepalive frames are not associated with a stream.
		if (frameKind == STREAM_FRAME_PING) {
			state->conn->sendOwned(serializeStreamControl(STREAM_FRAME_PONG));
			return;
		}
		if (frameKind == STREAM_FRAME_PONG) {
			return;
		}

		if (frameKind == STREAM_FRAME_OPEN) {
			context::Context ctx;
			if (deserialize(ctx, reader)) {
				return;
			}
			if (config_.allowSchemaMismatch) {
				ctx.clearSchema();
			}
			uint64_t serviceID = 0;
			if (serialize::deserialize(serviceID, reader)) {
				return;
			}
			uint64_t methodID = 0;
			if (serialize::deserialize(methodID, reader)) {
				return;
			}

			const auto& conn = state->conn;
			auto stream = std::make_shared<ServerStream>(conn, ctx, streamID, config_.streamRecvBufferSize, config_.streamRecvBufferBytes);
			std::string rejectReason;
			uint8_t rejectStatus = STREAM_STATUS_ERROR;
			{
				// Under mu_, so shutdown() either finds the stream or has already
				// cleared running_.
				std::lock_guard<std::mutex> lock(mu_);
				std::lock_guard<std::mutex> connLock(state->mu);
				if (state->closed) {
					return;
				}
				if (!running_) {
					rejectReason = "server shutting down";
					rejectStatus = ERROR_CODE_SERVER_SHUTTING_DOWN;
				} else if (state->streams.count(streamID) != 0) {
					rejectReason = "duplicate stream id";
				} else if (config_.maxConcurrentStreams > 0 && state->streamHandlers >= config_.maxConcurrentStreams) {
					rejectReason = "max concurrent streams exceeded";
				} else {
					state->streams[streamID] = stream;
					state->streamHandlers++;
					activeStreamHandlers_++;
				}
			}
			if (!rejectReason.empty()) {
				conn->sendOwned(serializeStreamClose(streamID, rejectStatus, rejectReason));
				return;
			}
			try {
				std::thread([this, state, stream, serviceID, methodID]() mutable {
					runStreamHandler(std::move(state), std::move(stream), serviceID, methodID);
				}).detach();
			} catch (const std::exception& e) {
				// Thread creation failed (e.g. thread limit reached): roll back
				// and reject the stream instead of terminating the process.
				{
					std::lock_guard<std::mutex> lock(mu_);
					std::lock_guard<std::mutex> connLock(state->mu);
					removeStreamLocked(*state, stream);
					state->streamHandlers--;
					activeStreamHandlers_--;
					handlersDone_.notify_all();
				}
				stream->die(error::Error("unable to start stream handler"));
				conn->sendOwned(serializeStreamClose(streamID, STREAM_STATUS_ERROR, "unable to start stream handler"));
				handleError(error::Error(std::string("unable to start stream handler thread: ") + e.what()));
			}
			return;
		}

		if (frameKind == STREAM_FRAME_CLOSE) {
			uint8_t status = 0;
			if (!serialize::deserialize(status, reader) && status == REQUEST_CANCELLED) {
				cancelRequest(*state, streamID);
				return;
			}
		}

		std::shared_ptr<ServerStream> stream;
		{
			std::lock_guard<std::mutex> lock(state->mu);
			auto it = state->streams.find(streamID);
			if (it == state->streams.end()) {
				return;
			}
			stream = it->second;
		}

		switch (frameKind) {
			case STREAM_FRAME_MESSAGE:
				if (stream->deliver(std::move(reader))) {
					// Bounded buffer overflowed: notify the client and drop the stream.
					state->conn->sendOwned(serializeStreamClose(streamID, STREAM_STATUS_ERROR, "stream receive buffer overflow"));
					removeStream(*state, stream);
				}
				break;
			case STREAM_FRAME_HALF_CLOSE:
				stream->halfClose();
				break;
			case STREAM_FRAME_CLOSE:
				stream->die(error::Error("stream cancelled by client"));
				removeStream(*state, stream);
				break;
			default:
				break;
		}
	}

	static void removeStream(ConnState& state, const std::shared_ptr<ServerStream>& stream)
	{
		std::lock_guard<std::mutex> lock(state.mu);
		removeStreamLocked(state, stream);
	}

	// cancelRequest flags the request with the given id, if it is queued or
	// running, as cancelled by the client.
	static void cancelRequest(ConnState& state, uint64_t id)
	{
		std::lock_guard<std::mutex> lock(state.mu);
		auto it = state.requests.find(id);
		if (it != state.requests.end()) {
			it->second->store(true, std::memory_order_relaxed);
		}
	}

	// runStreamHandler runs the handler on a detached per-stream thread and, on
	// every exit path, decrements the active-handler count so shutdown can wait.
	void runStreamHandler(ConnPtr state, std::shared_ptr<ServerStream> stream, uint64_t serviceID, uint64_t methodID)
	{
		{
			HandlerScope scope(HandlerKind::Stream);
			runStreamHandlerImpl(state, stream, serviceID, methodID);
		}
		stream.reset();
		state.reset();

		std::lock_guard<std::mutex> lock(mu_);
		--activeStreamHandlers_;
		handlersDone_.notify_all();
	}

	// runStreamHandlerImpl authorizes and runs a stream handler to completion,
	// then sends the terminal CLOSE frame. Exceptions from middleware or the
	// handler end the stream with an error instead of terminating the process.
	void runStreamHandlerImpl(const ConnPtr& state, const std::shared_ptr<ServerStream>& stream, uint64_t serviceID, uint64_t methodID)
	{
		uint64_t streamID = stream->streamID();

		const ServiceEntry* entry = findService(serviceID);

		bool finished = false;
		auto finish = [&](uint8_t status, const std::string& msg) {
			// End the stream for any handle the handler left behind: send() fails
			// rather than sending frames after the terminal CLOSE, and a thread
			// parked in recv() returns, since no later frame could wake it once
			// the stream is deregistered. Messages already buffered are still
			// delivered first.
			stream->die(error::Error("stream closed"));
			if (!finished) {
				finished = true;
				// Before the CLOSE, so a client that reacts to it by opening
				// another stream finds the slot free.
				std::lock_guard<std::mutex> lock(state->mu);
				removeStreamLocked(*state, stream);
				state->streamHandlers--;
			}
			state->conn->sendOwned(serializeStreamClose(streamID, status, msg));
		};

		if (!entry || !entry->streamHandler) {
			finish(STREAM_STATUS_ERROR, "service with id " + std::to_string(serviceID) + " does not support streaming");
			return;
		}

		std::string failure;
		try {
			// Authorize once on OPEN by running the middleware chain with a sentinel
			// request; message-oriented middleware (e.g. auth) gates the stream. The
			// sentinel is an owned shared_ptr passed through as the chain's response,
			// so no const-cast / aliasing is needed (the response is discarded).
			context::Context ctxCopy = stream->context();
			auto sentinel = std::make_shared<EmptyStreamMessage>();
			auto mwResult = scg::middleware::applyHandlerChain(
				ctxCopy, *sentinel, entry->middleware,
				[sentinel](scg::context::Context&, const scg::type::Message&) -> std::pair<std::shared_ptr<scg::type::Message>, scg::error::Error> {
					return std::make_pair(sentinel, nullptr);
				});
			if (mwResult.second) {
				finish(STREAM_STATUS_ERROR, mwResult.second.message());
				return;
			}

			auto err = entry->streamHandler(stream->context(), stream, methodID);
			if (err) {
				finish(stream->errorStatus(), err.message());
			} else {
				finish(STREAM_STATUS_OK, "");
			}
			return;
		} catch (const std::exception& e) {
			failure = std::string("stream handler threw: ") + e.what();
		} catch (...) {
			failure = "stream handler threw an unknown exception";
		}
		stream->die(error::Error(failure));
		finish(STREAM_STATUS_ERROR, failure);
		handleError(error::Error(failure));
	}

	const ServiceEntry* findService(uint64_t serviceID)
	{
		const Registry& reg = registry();
		auto it = reg.find(serviceID);
		return it == reg.end() ? nullptr : &it->second;
	}

	// handleUnary runs an admitted request (on a worker thread) and sends the
	// response.
	void handleUnary(UnaryRequest& req)
	{
		struct Release {
			Server* server;
			size_t bytes;
			~Release() { server->releaseUnary(bytes); }
		} release{this, req.frameBytes};

		if (!beginUnary()) {
			// Queued behind a shutdown: answer without running the handler.
			forgetRequest(*req.state, req.id, req.cancelled);
			req.state->conn->sendOwned(respondWithError(req.id, error::Error("server shutting down"), ERROR_CODE_SERVER_SHUTTING_DOWN));
			return;
		}
		struct Running {
			Server* server;
			~Running() { server->endUnary(); }
		} running{this};
		HandlerScope scope(HandlerKind::Unary);

		if (req.ctx.isCancelled()) {
			// Cancelled, expired or disconnected while queued: nobody is waiting
			// for the answer, so don't do the work.
			forgetRequest(*req.state, req.id, req.cancelled);
			req.state->conn->sendOwned(respondWithError(req.id, error::Error(req.cancelled->load() ? "request cancelled by client" : "request deadline exceeded")));
			return;
		}

		auto response = runUnary(req);
		forgetRequest(*req.state, req.id, req.cancelled);
		sendResponse(req.state->conn, req.id, std::move(response));
	}

	// runUnary returns a request's encoded response.
	std::vector<uint8_t> runUnary(UnaryRequest& req)
	{
		uint64_t serviceID = 0;
		if (serialize::deserialize(serviceID, req.reader)) {
			handleError(error::Error("Malformed request header"));
			return respondWithError(req.id, error::Error("malformed request"));
		}
		const ServiceEntry* entry = findService(serviceID);
		if (!entry || !entry->handler) {
			return respondWithError(req.id, error::Error("Service not found"));
		}
		try {
			return entry->handler(req.ctx, entry->middleware, req.id, req.reader);
		} catch (const std::exception& e) {
			// Answer the caller instead of leaving it waiting forever.
			handleError(error::Error(std::string("Error handling message: ") + e.what()));
			return respondWithError(req.id, error::Error(std::string("internal server error: ") + e.what()));
		} catch (...) {
			handleError(error::Error("Error handling message: unknown exception"));
			return respondWithError(req.id, error::Error("internal server error"));
		}
	}

	// sendResponse delivers a unary response. If it cannot be sent (e.g. it
	// exceeds the transport's send limit) the caller gets an error response
	// instead; if even that fails the connection is closed so the caller's
	// pending request fails rather than hanging.
	void sendResponse(const std::shared_ptr<Connection>& conn, uint64_t requestID, std::vector<uint8_t>&& response)
	{
		auto err = conn->sendOwned(std::move(response));
		if (!err) {
			return;
		}
		handleError(error::Error("failed to send response: " + err.message()));
		auto fallback = conn->sendOwned(respondWithError(requestID, error::Error("failed to send response: " + err.message())));
		if (fallback) {
			conn->close();
		}
	}

	// Get service handler by ID
	ServiceHandler getService(uint64_t serviceID) const
	{
		auto it = groupByServiceID_.find(serviceID);
		if (it != groupByServiceID_.end()) {
			return it->second->getService(serviceID);
		}
		return nullptr;
	}

	// Get middleware stack for a service
	std::vector<middleware::Middleware> getMiddlewareStack(uint64_t serviceID) const
	{
		auto it = groupByServiceID_.find(serviceID);
		if (it == groupByServiceID_.end()) {
			return {};
		}

		// Build middleware stack from root to leaf
		std::vector<std::shared_ptr<ServerGroup>> groups;
		auto group = it->second;
		while (group) {
			groups.push_back(group);
			group = group->parent();
		}

		// Reverse to get root to leaf order
		std::vector<middleware::Middleware> stack;
		for (auto rit = groups.rbegin(); rit != groups.rend(); ++rit) {
			const auto& mw = (*rit)->middleware();
			stack.insert(stack.end(), mw.begin(), mw.end());
		}

		return stack;
	}

	// Error handling. Never call with mu_ held: it runs the user's callback.
	void handleError(const error::Error& err)
	{
		if (err.message() == "connection closed") {
			// Normal connection close, don't log as error
			return;
		}

		if (config_.errorHandler) {
			config_.errorHandler(err);
		}
	}

	ServerConfig config_;
	std::shared_ptr<ServerTransport> transport_;

	std::shared_ptr<ServerGroup> rootGroup_;
	std::shared_ptr<ServerGroup> activeGroup_;
	std::map<uint64_t, std::shared_ptr<ServerGroup>> groupByServiceID_;
	std::vector<std::shared_ptr<ServerGroup>> ownedGroups_;
	std::atomic<const Registry*> registry_{nullptr}; // rebuilt lazily after changes
	std::vector<std::unique_ptr<const Registry>> registries_; // see registry()

	std::atomic<bool> running_;
	std::map<uint64_t, ConnPtr> connections_;
	std::atomic<uint64_t> nextConnectionID_;

	// Streaming state. Handler threads are detached and tracked by a counter so
	// finished handlers free their thread resources immediately (rather than
	// accumulating until shutdown); shutdown waits for the count to reach zero.
	std::map<uint64_t, StreamHandler> streamServices_;
	int activeStreamHandlers_ = 0;
	// Unary requests admitted to the worker pool (queued or running), for the
	// pending-request bounds, and those whose handler has started, which
	// shutdown waits for.
	std::atomic<size_t> pendingUnary_{0};
	std::atomic<size_t> pendingUnaryBytes_{0};
	std::atomic<size_t> runningUnary_{0};
	std::condition_variable handlersDone_;

	std::thread transportThread_;
	mutable std::mutex mu_;
	std::mutex shutdownMu_;

	// Server-initiated keepalive: a scanner thread PINGs idle connections and
	// closes silent (dead) ones.
	std::thread keepaliveThread_;
	std::mutex keepaliveMu_;
	std::condition_variable keepaliveCv_;

	// Declared last so it is destroyed first; ~Server joins it explicitly
	// before any other member goes away.
	WorkerPool<UnaryRequest> workers_;
};

// Helper function to create a message response
template<typename T>
std::vector<uint8_t> respondWithMessage(uint64_t requestID, const T& msg)
{
	using scg::serialize::bit_size; // ADL trickery

	uint32_t bitSize =
		bit_size(RESPONSE_PREFIX) +
		bit_size(requestID) +
		bit_size(MESSAGE_RESPONSE) +
		bit_size(msg);

	serialize::Writer writer(serialize::bits_to_bytes(bitSize));
	writer.write(RESPONSE_PREFIX);
	writer.write(requestID);
	writer.write(MESSAGE_RESPONSE);
	writer.write(msg);

	return std::move(writer).take();
}

} // namespace rpc
} // namespace scg
