#pragma once

#include "scg/tcp/connection.h"
#include "scg/tcp/transport_client.h"

#include <asio/dispatch.hpp>

#include <algorithm>
#include <chrono>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace scg {
namespace tcp {

struct ServerTransportConfig {
	int port = 0;
	uint32_t maxSendMessageSize = 0; // 0 for no limit
	uint32_t maxRecvMessageSize = scg::rpc::DEFAULT_MAX_RECV_MESSAGE_SIZE; // 0 disables the cap
	size_t maxWriteQueueBytes = DEFAULT_MAX_WRITE_QUEUE_BYTES; // 0 disables the cap
	// ioThreads is the number of threads that read and write the connections (0 =
	// half the hardware threads, between 1 and 4). Each connection is served by
	// one of them.
	size_t ioThreads = 0;
};

namespace detail {

// ioThreadCount resolves an ioThreads setting.
inline size_t ioThreadCount(size_t configured)
{
	if (configured > 0) {
		return configured;
	}
	size_t half = std::thread::hardware_concurrency() / 2;
	return (std::min)((std::max)(half, size_t(1)), size_t(4));
}

// ServerLoops is a server transport's I/O loops, one per thread. The first also
// runs the listener. A connection stays on one loop for life, so everything that
// happens to it happens on one thread.
template <typename Conn>
class ServerLoops {
public:
	explicit ServerLoops(size_t count)
		: loops_(count)
	{
	}

	size_t size() const { return loops_.size(); }
	const std::shared_ptr<asio::io_context>& io(size_t i) const { return loops_[i].io; }

	// next picks the loop for a new connection (first loop's thread only).
	size_t next() { return next_++ % loops_.size(); }

	// add tracks a connection of loop i. Call it on that loop, or while no thread
	// runs it.
	void add(size_t i, const std::shared_ptr<Conn>& conn) { loops_[i].conns.add(conn); }

	// closeConnections closes the connections of loop i, under the same rule.
	void closeConnections(size_t i)
	{
		for (auto& conn : loops_[i].conns.snapshot()) {
			conn->closeNow();
		}
	}

	// run runs every loop, the first on this thread, until all are stopped. It
	// then runs the completions left over, such as those of the operations that
	// closing the sockets aborted, so that connection callbacks fire and release
	// their state.
	void run()
	{
		std::vector<std::thread> threads;
		for (size_t i = 1; i < loops_.size(); ++i) {
			auto io = loops_[i].io;
			if (io->stopped()) {
				io->restart();
			}
			threads.emplace_back([io]() {
				auto guard = asio::make_work_guard(*io); // may have no connections yet
				io->run();
			});
		}
		loops_[0].io->run();
		for (auto& thread : threads) {
			thread.join();
		}
		drain();
	}

	// drain runs leftover completions; only while no thread runs the loops. One
	// loop's may add to another's, but the first's only can when it still had a
	// connection to hand over.
	void drain()
	{
		for (auto& loop : loops_) {
			drainIoContext(*loop.io);
		}
	}

	void stop()
	{
		for (auto& loop : loops_) {
			loop.io->stop();
		}
	}

private:
	struct Loop {
		// Declared first so it is destroyed last. The argument says that a single
		// thread runs the loop.
		std::shared_ptr<asio::io_context> io = std::make_shared<asio::io_context>(1);
		ConnectionRegistry<Conn> conns;
	};
	std::deque<Loop> loops_;
	size_t next_ = 0;
};

// ServerLoopState coordinates runEventLoop() (on the server's transport thread)
// with stop() (from any thread). The transport must be owned by a shared_ptr.
class ServerLoopState {
public:
	// beginRun marks the loop running; returns false (and leaves it not
	// running) if the transport was already stopped before the loop started.
	// Checked under the same mutex as markStopping(), so stop() either sees the
	// loop running (and posts its close onto it) or the loop never runs.
	bool beginRun(asio::io_context& io)
	{
		std::lock_guard<std::mutex> lock(mu_);
		if (stopping_) {
			return false;
		}
		if (io.stopped()) {
			io.restart();
		}
		running_ = true;
		return true;
	}

	void endRun()
	{
		std::lock_guard<std::mutex> lock(mu_);
		running_ = false;
	}

	// markStopping returns whether the loop is currently running (in which case
	// the caller must post the close onto the loop).
	bool markStopping()
	{
		std::lock_guard<std::mutex> lock(mu_);
		stopping_ = true;
		return running_;
	}

	void clearStopping()
	{
		std::lock_guard<std::mutex> lock(mu_);
		stopping_ = false;
	}

	bool stopping()
	{
		std::lock_guard<std::mutex> lock(mu_);
		return stopping_;
	}

private:
	std::mutex mu_;
	bool running_ = false;
	bool stopping_ = false;
};

// AcceptBackoff spaces out accept retries after errors such as EMFILE so a
// persistent failure does not spin the I/O thread.
class AcceptBackoff {
public:
	std::chrono::milliseconds next()
	{
		delay_ = delay_.count() == 0 ? std::chrono::milliseconds(10) : (std::min)(delay_ * 2, std::chrono::milliseconds(1000));
		return delay_;
	}
	void reset() { delay_ = std::chrono::milliseconds(0); }

private:
	std::chrono::milliseconds delay_{0};
};

// ServerTransportBase is what the TCP and TCP+TLS server transports share: the
// listener, the I/O loops and their shutdown. Conn is the connection type. The
// transport must be owned by a shared_ptr.
template <typename Conn>
class ServerTransportBase : public scg::rpc::ServerTransport, public std::enable_shared_from_this<ServerTransportBase<Conn>> {
public:
	void setOnConnection(std::function<void(std::shared_ptr<scg::rpc::Connection>)> handler) override
	{
		onConnectionHandler_ = handler;
	}

	error::Error startListening() override
	{
		if (this->weak_from_this().expired()) {
			return error::Error(std::string(name_) + " server transport must be owned by a std::shared_ptr");
		}
		try {
			SCG_LOG_INFO(std::string(name_) + " server listening on port " + std::to_string(port_));
			asio::ip::tcp::endpoint endpoint(asio::ip::tcp::v4(), static_cast<asio::ip::port_type>(port_));
			acceptor_.open(endpoint.protocol());
			acceptor_.set_option(asio::ip::tcp::acceptor::reuse_address(true));
			acceptor_.bind(endpoint);
			acceptor_.listen();

			state_.clearStopping();
			startAccept();

			return nullptr;
		} catch (const std::exception& e) {
			SCG_LOG_ERROR(std::string(name_) + " server failed to start: " + e.what());
			asio::error_code ec;
			acceptor_.close(ec);
			return error::Error(e.what());
		}
	}

	// runEventLoop reads and writes the connections. Unary handlers run on the
	// server's worker pool and stream handlers on their own threads, so these
	// threads only do I/O.
	void runEventLoop() override
	{
		if (!state_.beginRun(*loops_.io(0))) {
			return; // stopped before the loops started
		}
		loops_.run();
		state_.endRun();
	}

	// stop closes the listener and every accepted connection, then stops the
	// loops. Safe from any thread.
	void stop() override
	{
		SCG_LOG_INFO(std::string("Stopping ") + name_ + " server");
		if (!state_.markStopping()) {
			// No loop is running: nothing else touches the sockets.
			closeAll();
			loops_.drain();
			return;
		}
		auto self = this->shared_from_this();
		for (size_t i = 0; i < loops_.size(); ++i) {
			asio::post(*loops_.io(i), [self, i]() {
				self->closeLoop(i);
				self->loops_.io(i)->stop();
			});
		}
	}

protected:
	ServerTransportBase(const char* name, int port, size_t ioThreads)
		: loops_(ioThreadCount(ioThreads))
		, name_(name)
		, port_(port)
		, acceptor_(*loops_.io(0))
		, retryTimer_(*loops_.io(0))
	{
	}

	// destroy is called by the destructor of the final class. No handler can reach
	// it any more (they hold weak references); this closes everything and runs the
	// aborted completions so that nothing queued keeps a connection alive.
	void destroy()
	{
		if (!state_.markStopping()) {
			closeAll();
			loops_.drain();
			return;
		}
		if (loops_.io(0)->get_executor().running_in_this_thread()) {
			closeLoop(0);
		}
		loops_.stop();
	}

	// serve takes over a socket accepted for loop i (on that loop), calling
	// onConnected once it is ready for use.
	virtual void serve(size_t i, asio::ip::tcp::socket socket) = 0;

	// closePending closes the sockets of loop i that serve was given but that are
	// not connections yet.
	virtual void closePending(size_t) {}

	void onConnected(size_t i, const std::shared_ptr<Conn>& conn)
	{
		SCG_LOG_INFO(std::string(name_) + " server accepted new connection");
		loops_.add(i, conn);
		if (onConnectionHandler_) {
			onConnectionHandler_(conn);
		}
	}

	bool stopping() { return state_.stopping(); }

	// Declared before every I/O object so it is destroyed after them.
	ServerLoops<Conn> loops_;

private:
	void closeLoop(size_t i)
	{
		if (i == 0) {
			asio::error_code ec;
			acceptor_.close(ec);
			retryTimer_.cancel();
		}
		closePending(i);
		loops_.closeConnections(i);
	}

	void closeAll()
	{
		for (size_t i = 0; i < loops_.size(); ++i) {
			closeLoop(i);
		}
	}

	void startAccept()
	{
		std::weak_ptr<ServerTransportBase> weak = this->shared_from_this();
		size_t i = loops_.next();
		// The socket belongs to loop i; accepting it happens on the first.
		acceptor_.async_accept(*loops_.io(i), [weak, i](const std::error_code& error, asio::ip::tcp::socket socket) {
			if (auto self = weak.lock()) {
				self->onAccept(i, error, std::move(socket));
			}
		});
	}

	void onAccept(size_t i, const std::error_code& error, asio::ip::tcp::socket socket)
	{
		std::weak_ptr<ServerTransportBase> weak = this->shared_from_this();
		if (error) {
			if (error == asio::error::operation_aborted || stopping()) {
				return; // clean shutdown
			}
			// e.g. EMFILE: back off instead of spinning on immediate failures.
			SCG_LOG_ERROR(std::string(name_) + " server accept error: " + error.message());
			retryTimer_.expires_after(backoff_.next());
			retryTimer_.async_wait([weak](const std::error_code& ec) {
				auto self = weak.lock();
				if (ec || !self) {
					return;
				}
				self->startAccept();
			});
			return;
		}
		backoff_.reset();
		// If the server is stopping, the loop closes the socket by dropping it: it
		// either still runs this, or drain() does.
		asio::dispatch(*loops_.io(i), [weak, i, socket = std::move(socket)]() mutable {
			auto self = weak.lock();
			if (self && !self->stopping()) {
				self->serve(i, std::move(socket));
			}
		});
		if (!stopping()) {
			startAccept();
		}
	}

	const char* name_;
	int port_;
	asio::ip::tcp::acceptor acceptor_;
	asio::steady_timer retryTimer_;
	AcceptBackoff backoff_;
	ServerLoopState state_;
	std::function<void(std::shared_ptr<scg::rpc::Connection>)> onConnectionHandler_;
};

} // namespace detail

class ServerTransportTCP : public detail::ServerTransportBase<ConnectionTCP> {
public:
	ServerTransportTCP(const ServerTransportConfig& config)
		: ServerTransportBase("TCP", config.port, config.ioThreads)
		, config_(config)
	{
	}

	~ServerTransportTCP() override
	{
		destroy();
	}

private:
	void serve(size_t i, asio::ip::tcp::socket socket) override
	{
		onConnected(i, std::make_shared<ConnectionTCP>(std::move(socket), config_.maxSendMessageSize, config_.maxRecvMessageSize, loops_.io(i), config_.maxWriteQueueBytes));
	}

	ServerTransportConfig config_;
};

} // namespace tcp
} // namespace scg
