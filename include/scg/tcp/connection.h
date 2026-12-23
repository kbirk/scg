#pragma once

#ifndef ASIO_STANDALONE
#define ASIO_STANDALONE
#endif
#include <asio/bind_executor.hpp>
#include <asio/executor_work_guard.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/post.hpp>
#include <asio/read.hpp>
#include <asio/steady_timer.hpp>
#include <asio/strand.hpp>
#include <asio/write.hpp>
#ifndef SCG_MINIMAL_INCLUDES
// Kept for source compatibility with code relying on the transitive includes.
#include <asio.hpp>
#include <iostream>
#endif

#include "scg/transport.h"
#include "scg/error.h"
#include "scg/logger.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <future>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace scg {
namespace tcp {

// DEFAULT_MAX_WRITE_QUEUE_BYTES bounds the bytes a connection will buffer for a
// peer that is not reading. 64 MiB is twice the default maximum frame size, so
// bursts of large responses still fit, while a stalled or malicious peer cannot
// grow the sender's memory without bound. One frame is always accepted when the
// queue is empty, so a single message larger than the cap still goes through.
// When the cap is exceeded the connection is failed (the peer sees it close).
// Set maxWriteQueueBytes to 0 to disable the cap.
constexpr size_t DEFAULT_MAX_WRITE_QUEUE_BYTES = 64u << 20; // 64 MiB

// DEFAULT_CONNECT_TIMEOUT bounds a connect (resolve + TCP connect + TLS
// handshake) that is not otherwise bounded by a call deadline.
constexpr std::chrono::milliseconds DEFAULT_CONNECT_TIMEOUT{10000};

namespace detail {

// CLOSE_FLUSH_TIMEOUT is how long a locally requested close() waits for queued
// writes (and, for TLS, the close_notify exchange) before forcing the socket
// shut.
constexpr std::chrono::milliseconds CLOSE_FLUSH_TIMEOUT{1000};

// INITIAL_BODY_ALLOC is the most memory allocated for a frame on the strength of
// its length header alone, so a peer cannot make this side allocate the full
// receive limit by sending only a header. Once that much of a larger body has
// arrived, its full length is reserved (growing in steps would copy the data
// each time), but the buffer is still only filled in as data arrives, to at most
// BODY_GROWTH times what has been received.
constexpr size_t INITIAL_BODY_ALLOC = 64u << 10; // 64 KiB
constexpr size_t BODY_GROWTH = 4;

// Frames are read through a buffer, so many small ones take a single system call.
// It starts small, as most connections are idle most of the time, and doubles up
// to the maximum as reads fill it. Frames that don't fit are read in place.
constexpr size_t MIN_READ_BUFFER = 4u << 10;  // 4 KiB
constexpr size_t MAX_READ_BUFFER = 64u << 10; // 64 KiB

// Frames queued while a write is under way go out together in the next one. A
// write takes frames until it reaches either limit.
constexpr size_t MAX_WRITE_BATCH = 256u << 10; // bytes, 256 KiB
constexpr size_t MAX_WRITE_PIECES = 64;        // buffers (what one system call takes)

// The capacity an idle connection keeps for its next write.
constexpr size_t MAX_IDLE_BATCH = 16u << 10; // bytes
constexpr size_t MAX_IDLE_QUEUE = 1024;      // frames

// drainIoContext runs the completions left in a stopped io_context (aborted
// operations on sockets closed during shutdown, posted closes, ...) so that no
// queued handler keeps a connection alive. Every socket is closed by then, so
// the loop terminates; the iteration cap is only a backstop.
inline void drainIoContext(asio::io_context& io)
{
	for (int i = 0; i < 10000; ++i) {
		io.restart();
		if (io.poll() == 0) {
			break;
		}
	}
}

// PlainStreamOps adapts a raw TCP socket for StreamConnection.
struct PlainStreamOps {
	static asio::ip::tcp::socket& lowest(asio::ip::tcp::socket& s) { return s; }

	// Copying a small frame into a shared buffer is cheaper than another entry in
	// a gathered write (writev); larger payloads are written from where they are.
	static constexpr size_t coalesceLimit = 4u << 10;

	static bool isCleanEof(const asio::error_code& ec) { return ec == asio::error::eof; }

	template <typename Conn>
	static void finishClose(const std::shared_ptr<Conn>& self)
	{
		self->closeLowestNow();
	}
};

// StreamConnection is the length-prefixed (4-byte big-endian) framed connection
// shared by the plain TCP and TCP+TLS transports, on both client and server.
//
// Threading: every socket operation, the read buffers and the user callbacks run
// on a per-connection strand. send()/sendOwned()/close() are
// safe from any thread. When constructed with an io_context keep-alive, the
// connection holds the io_context so it can safely outlive its transport (the
// transport closes it and drains pending handlers on shutdown).
template <typename Stream, typename Ops>
class StreamConnection : public scg::rpc::Connection, public std::enable_shared_from_this<StreamConnection<Stream, Ops>> {
public:
	using Self = StreamConnection<Stream, Ops>;

	StreamConnection(Stream stream,
		uint32_t maxSendMessageSize,
		uint32_t maxRecvMessageSize,
		std::shared_ptr<asio::io_context> ioKeepAlive,
		size_t maxWriteQueueBytes)
		: ioKeepAlive_(std::move(ioKeepAlive))
		, stream_(std::move(stream))
		, strand_(asio::make_strand(stream_.get_executor()))
		, closeTimer_(strand_)
		, maxSendMessageSize_(maxSendMessageSize)
		, maxRecvMessageSize_(maxRecvMessageSize)
		, maxWriteQueueBytes_(maxWriteQueueBytes)
	{
		auto& sock = Ops::lowest(stream_);
		if (sock.is_open()) {
			asio::error_code ec;
			sock.set_option(asio::ip::tcp::no_delay(true), ec);
		}
	}

	error::Error send(const std::vector<uint8_t>& data) override
	{
		if (closed_.load(std::memory_order_acquire)) {
			return error::Error("Connection closed");
		}
		return sendOwned(std::vector<uint8_t>(data));
	}

	error::Error sendOwned(std::vector<uint8_t>&& data) override
	{
		if (closed_.load(std::memory_order_acquire)) {
			return error::Error("Connection closed");
		}
		if (data.size() > UINT32_MAX) {
			return error::Error("Message size exceeds the 4 GiB frame limit");
		}
		uint32_t len = static_cast<uint32_t>(data.size());
		if (maxSendMessageSize_ > 0 && len > maxSendMessageSize_) {
			return error::Error("Message size exceeds send limit");
		}

		size_t frameBytes = size_t(len) + 4;
		size_t prev = queuedBytes_.fetch_add(frameBytes, std::memory_order_relaxed);
		if (maxWriteQueueBytes_ > 0 && prev > 0 && prev + frameBytes > maxWriteQueueBytes_) {
			queuedBytes_.fetch_sub(frameBytes, std::memory_order_relaxed);
			SCG_LOG_ERROR("TCP write queue limit exceeded; failing connection");
			resetAsync("Write queue limit exceeded (peer is not reading)");
			return error::Error("Write queue limit exceeded");
		}

		{
			std::lock_guard<std::mutex> lock(writeMu_);
			outbox_.push_back(std::move(data));
			if (writeActive_) {
				return nullptr; // the write under way picks it up when it ends
			}
			writeActive_ = true;
		}
		auto self = this->shared_from_this();
		asio::post(strand_, [self]() {
			self->writeNext();
		});
		return nullptr;
	}

	void setMessageHandler(std::function<void(const std::vector<uint8_t>&)> handler) override
	{
		messageHandler_ = std::move(handler);
		startReading();
	}

	void setOwnedMessageHandler(std::function<void(std::vector<uint8_t>&&)> handler) override
	{
		ownedMessageHandler_ = std::move(handler);
		startReading();
	}

	void setFailHandler(std::function<void(const error::Error&)> handler) override
	{
		failHandler_ = std::move(handler);
	}

	void setCloseHandler(std::function<void()> handler) override
	{
		closeHandler_ = std::move(handler);
	}

	// close flushes queued writes (bounded by CLOSE_FLUSH_TIMEOUT), sends a TLS
	// close_notify where applicable, then closes the socket. The close handler
	// fires once the read loop observes the close.
	error::Error close() override
	{
		bool expected = false;
		if (closed_.compare_exchange_strong(expected, true)) {
			closedLocally_.store(true, std::memory_order_release);
			SCG_LOG_INFO("TCP connection closing");
			auto self = this->shared_from_this();
			asio::post(strand_, [self]() {
				self->beginClose();
			});
		}
		return nullptr;
	}

	// closeNow closes the socket immediately, without flushing. Only call it on
	// the I/O thread or while no thread runs the io_context (transport
	// shutdown); the aborted operations then report the close.
	void closeNow()
	{
		closed_.store(true, std::memory_order_release);
		closedLocally_.store(true, std::memory_order_release);
		closeLowestNow();
	}

	bool isClosed() const
	{
		return closed_.load(std::memory_order_acquire);
	}

	// Used by the stream ops (on the strand).
	Stream& stream() { return stream_; }
	asio::strand<typename Stream::executor_type>& strand() { return strand_; }

	void closeLowestNow()
	{
		asio::error_code ec;
		closeTimer_.cancel();
		auto& sock = Ops::lowest(stream_);
		if (sock.is_open()) {
			sock.shutdown(asio::ip::tcp::socket::shutdown_both, ec);
			sock.close(ec);
		}
	}

private:
	void startReading()
	{
		auto self = this->shared_from_this();
		asio::post(strand_, [self]() {
			self->readSome();
		});
	}

	// writeNext starts writing the frames that are queued. With none left it marks
	// the connection idle, so the next send starts a write itself.
	void writeNext()
	{
		if (terminated_) {
			dropWrites();
			return;
		}
		if (writePos_ == writeQueue_.size()) {
			writeQueue_.clear();
			writePos_ = 0;
			// A burst must not leave an idle connection holding on to its memory.
			if (writeQueue_.capacity() > MAX_IDLE_QUEUE) {
				std::vector<std::vector<uint8_t>>().swap(writeQueue_);
			}
			std::lock_guard<std::mutex> lock(writeMu_);
			writeQueue_.swap(outbox_);
			if (writeQueue_.empty()) {
				writeActive_ = false;
			}
		}
		if (writeQueue_.empty()) {
			if (batch_.capacity() > MAX_IDLE_BATCH) {
				std::vector<uint8_t>().swap(batch_);
			}
			if (closePending_) {
				finishCloseNow();
			}
			return;
		}

		// Decide how many frames to take, and so how much batch_ must hold: the
		// pieces point into it, so it must not grow while they are collected.
		size_t frames = 0;
		size_t copied = 0;
		size_t pieces = 1;
		batchBytes_ = 0;
		while (writePos_ + frames < writeQueue_.size() && batchBytes_ < MAX_WRITE_BATCH && pieces + 2 <= MAX_WRITE_PIECES) {
			size_t size = writeQueue_[writePos_ + frames++].size();
			batchBytes_ += size + 4;
			copied += 4;
			if (size <= Ops::coalesceLimit) {
				copied += size;
			} else {
				pieces += 2;
			}
		}
		batch_.clear();
		batch_.reserve(copied);
		pieces_.clear();
		size_t start = 0;
		auto endPiece = [&]() {
			if (batch_.size() > start) {
				pieces_.push_back(asio::buffer(batch_.data() + start, batch_.size() - start));
				start = batch_.size();
			}
		};
		for (size_t i = 0; i < frames; ++i) {
			const auto& payload = writeQueue_[writePos_ + i];
			uint32_t len = static_cast<uint32_t>(payload.size());
			for (int shift = 24; shift >= 0; shift -= 8) {
				batch_.push_back(static_cast<uint8_t>(len >> shift));
			}
			if (payload.size() <= Ops::coalesceLimit) {
				batch_.insert(batch_.end(), payload.begin(), payload.end());
			} else {
				endPiece();
				pieces_.push_back(asio::buffer(payload));
			}
		}
		endPiece();
		batchFrames_ = frames;

		auto self = this->shared_from_this();
		auto onWritten = asio::bind_executor(strand_, [self](std::error_code ec, std::size_t /*length*/) {
			self->onWrite(ec);
		});
		if (pieces_.size() == 1) {
			asio::async_write(stream_, pieces_.front(), std::move(onWritten));
		} else {
			asio::async_write(stream_, pieces_, std::move(onWritten));
		}
	}

	void onWrite(const std::error_code& ec)
	{
		if (ec || terminated_) {
			dropWrites();
			if (!terminated_) {
				bool clean = closedLocally_.load(std::memory_order_acquire);
				if (!clean) {
					SCG_LOG_ERROR("TCP write error: " + ec.message());
				}
				onTerminal(clean, ec.message());
			}
			return;
		}
		queuedBytes_.fetch_sub(batchBytes_, std::memory_order_relaxed);
		for (size_t i = 0; i < batchFrames_; ++i) {
			std::vector<uint8_t>().swap(writeQueue_[writePos_ + i]);
		}
		writePos_ += batchFrames_;
		writeNext();
	}

	// dropWrites discards everything queued on a connection that is over. It
	// leaves writeActive_ set: nothing more is written.
	void dropWrites()
	{
		writeQueue_.clear();
		writePos_ = 0;
		std::lock_guard<std::mutex> lock(writeMu_);
		outbox_.clear();
		queuedBytes_.store(0, std::memory_order_relaxed);
	}

	// readSome reads whatever has arrived into the read buffer.
	void readSome()
	{
		if (terminated_) {
			return;
		}
		if (readBuffer_.empty()) {
			readBuffer_.resize(MIN_READ_BUFFER);
		}
		auto self = this->shared_from_this();
		stream_.async_read_some(asio::buffer(readBuffer_.data() + buffered_, readBuffer_.size() - buffered_),
			asio::bind_executor(strand_, [self](std::error_code ec, std::size_t length) {
				self->onRead(ec, length);
			}));
	}

	// onRead delivers the complete frames in the read buffer. What is left is the
	// start of one more: it stays in the buffer if the whole frame fits there, and
	// otherwise the rest is read straight into the frame's own memory.
	void onRead(const std::error_code& ec, size_t length)
	{
		if (ec) {
			onReadError(ec);
			return;
		}
		buffered_ += length;
		bool full = buffered_ == readBuffer_.size();
		size_t pos = 0;
		while (buffered_ - pos >= 4) {
			const uint8_t* at = readBuffer_.data() + pos;
			uint32_t len = (uint32_t(at[0]) << 24) | (uint32_t(at[1]) << 16) | (uint32_t(at[2]) << 8) | uint32_t(at[3]);
			if (maxRecvMessageSize_ > 0 && len > maxRecvMessageSize_) {
				SCG_LOG_ERROR("TCP message size exceeds receive limit");
				onTerminal(false, "Message size exceeds receive limit");
				return;
			}
			size_t available = buffered_ - pos - 4;
			if (available >= len) {
				pos += 4 + size_t(len);
				deliver(std::vector<uint8_t>(at + 4, at + 4 + len));
				if (terminated_) {
					return;
				}
				continue;
			}
			if (size_t(len) + 4 <= readBuffer_.size()) {
				break;
			}
			bodyLen_ = len;
			body_.clear();
			body_.reserve((std::min)(bodyLen_, INITIAL_BODY_ALLOC));
			body_.insert(body_.end(), at + 4, at + 4 + available);
			buffered_ = 0;
			readBody();
			return;
		}
		buffered_ -= pos;
		if (pos > 0 && buffered_ > 0) {
			std::memmove(readBuffer_.data(), readBuffer_.data() + pos, buffered_);
		}
		if (full && readBuffer_.size() < MAX_READ_BUFFER) {
			readBuffer_.resize(readBuffer_.size() * 2);
		}
		readSome();
	}

	// readBody reads the next part of a frame too large for the read buffer.
	// body_ holds exactly the bytes received so far; see INITIAL_BODY_ALLOC for
	// how it grows.
	void readBody()
	{
		size_t received = body_.size();
		size_t next = (std::min)(bodyLen_, received < INITIAL_BODY_ALLOC ? INITIAL_BODY_ALLOC : received * BODY_GROWTH);
		body_.reserve(received < INITIAL_BODY_ALLOC ? next : bodyLen_);
		body_.resize(next);
		auto self = this->shared_from_this();
		asio::async_read(stream_, asio::buffer(body_.data() + received, next - received),
			asio::bind_executor(strand_, [self](std::error_code ec, std::size_t /*length*/) {
				self->onBody(ec);
			}));
	}

	void onBody(const std::error_code& ec)
	{
		if (ec) {
			onReadError(ec);
			return;
		}
		if (body_.size() < bodyLen_) {
			readBody();
			return;
		}
		std::vector<uint8_t> frame = std::move(body_);
		body_.clear();
		deliver(std::move(frame));
		readSome();
	}

	void deliver(std::vector<uint8_t>&& frame)
	{
		if (ownedMessageHandler_) {
			ownedMessageHandler_(std::move(frame));
		} else if (messageHandler_) {
			messageHandler_(frame);
		}
	}

	void onReadError(const std::error_code& ec)
	{
		bool clean = Ops::isCleanEof(ec) || closedLocally_.load(std::memory_order_acquire);
		if (!clean) {
			SCG_LOG_ERROR("TCP read error: " + ec.message());
		}
		onTerminal(clean, ec.message());
	}

	// resetAsync fails the connection and drops what the system has yet to send,
	// which it would otherwise hold on to for as long as the peer does not read.
	void resetAsync(const std::string& message)
	{
		auto self = this->shared_from_this();
		asio::post(strand_, [self, message]() {
			asio::error_code ec;
			Ops::lowest(self->stream_).set_option(asio::socket_base::linger(true, 0), ec);
			self->onTerminal(false, message);
		});
	}

	// onTerminal reports the terminal event exactly once, then closes the socket
	// and releases the user callbacks (on the strand).
	void onTerminal(bool clean, const std::string& message)
	{
		if (terminated_) {
			return;
		}
		terminated_ = true;
		closed_.store(true, std::memory_order_release);

		if (clean) {
			if (closeHandler_) {
				closeHandler_();
			}
		} else if (failHandler_) {
			failHandler_(error::Error(message));
		}

		closeLowestNow();

		messageHandler_ = nullptr;
		ownedMessageHandler_ = nullptr;
		failHandler_ = nullptr;
		closeHandler_ = nullptr;
	}

	void beginClose()
	{
		if (terminated_) {
			closeLowestNow();
			return;
		}
		// Bound the whole graceful close; the timer forces the socket shut.
		auto self = this->shared_from_this();
		closeTimer_.expires_after(CLOSE_FLUSH_TIMEOUT);
		closeTimer_.async_wait([self](const std::error_code& ec) {
			if (!ec) {
				self->closeLowestNow();
			}
		});
		closePending_ = true;
		{
			std::lock_guard<std::mutex> lock(writeMu_);
			if (writeActive_) {
				return; // writeNext finishes the close once everything is flushed
			}
		}
		finishCloseNow();
	}

	void finishCloseNow()
	{
		closePending_ = false;
		Ops::finishClose(this->shared_from_this());
	}

	// Declared first so it is destroyed last: the socket, strand and timer must
	// be destroyed before their io_context.
	std::shared_ptr<asio::io_context> ioKeepAlive_;
	Stream stream_;
	asio::strand<typename Stream::executor_type> strand_;
	asio::steady_timer closeTimer_;

	std::function<void(const std::vector<uint8_t>&)> messageHandler_;
	std::function<void(std::vector<uint8_t>&&)> ownedMessageHandler_;
	std::function<void(const error::Error&)> failHandler_;
	std::function<void()> closeHandler_;

	std::atomic<bool> closed_{false};
	std::atomic<bool> closedLocally_{false};
	std::atomic<size_t> queuedBytes_{0};

	// Frames handed over by senders, and whether a write is under way or posted.
	std::mutex writeMu_;
	std::vector<std::vector<uint8_t>> outbox_;
	bool writeActive_ = false;

	// strand-only state
	bool terminated_ = false;
	bool closePending_ = false;
	std::vector<std::vector<uint8_t>> writeQueue_; // taken from outbox_
	size_t writePos_ = 0;                          // frames before it have been written
	// The write under way: batchFrames_ frames from writePos_, as pieces of batch_
	// (headers and small payloads) and payloads written in place.
	std::vector<uint8_t> batch_;
	std::vector<asio::const_buffer> pieces_;
	size_t batchFrames_ = 0;
	size_t batchBytes_ = 0;
	std::vector<uint8_t> readBuffer_;
	size_t buffered_ = 0; // bytes in readBuffer_ not yet delivered
	std::vector<uint8_t> body_;
	size_t bodyLen_ = 0; // declared length of the frame being read

	uint32_t maxSendMessageSize_;
	uint32_t maxRecvMessageSize_;
	size_t maxWriteQueueBytes_;
};

// ConnectionRegistry tracks a transport's live connections (weakly) so the
// transport can close them all on shutdown.
template <typename Conn>
class ConnectionRegistry {
public:
	void add(const std::shared_ptr<Conn>& conn)
	{
		std::lock_guard<std::mutex> lock(mu_);
		// Prune expired entries so the registry does not grow with churn.
		if (conns_.size() >= nextPrune_) {
			std::vector<std::weak_ptr<Conn>> live;
			for (auto& w : conns_) {
				if (!w.expired()) {
					live.push_back(w);
				}
			}
			conns_.swap(live);
			nextPrune_ = conns_.size() * 2 + 16;
		}
		conns_.push_back(conn);
	}

	std::vector<std::shared_ptr<Conn>> snapshot()
	{
		std::lock_guard<std::mutex> lock(mu_);
		std::vector<std::shared_ptr<Conn>> out;
		for (auto& w : conns_) {
			if (auto c = w.lock()) {
				out.push_back(std::move(c));
			}
		}
		return out;
	}

	void clear()
	{
		std::lock_guard<std::mutex> lock(mu_);
		conns_.clear();
	}

private:
	std::mutex mu_;
	std::vector<std::weak_ptr<Conn>> conns_;
	size_t nextPrune_ = 16;
};


// ClientIoThread owns a client transport's io_context and the thread running
// it. shutdown() closes the transport's connections on the I/O thread, stops
// and joins the thread, then drains the leftover completions so no queued
// handler keeps a connection (or the io_context) alive.
class ClientIoThread {
public:
	ClientIoThread()
		: io_(std::make_shared<asio::io_context>())
		, guard_(std::make_unique<asio::executor_work_guard<asio::io_context::executor_type>>(asio::make_work_guard(*io_)))
	{
		auto io = io_;
		thread_ = std::thread([io]() {
			io->run();
		});
	}

	~ClientIoThread()
	{
		shutdown([]() {});
	}

	const std::shared_ptr<asio::io_context>& context() const
	{
		return io_;
	}

	bool stopped()
	{
		std::lock_guard<std::mutex> lock(mu_);
		return stopped_;
	}

	// post runs fn on the I/O thread; returns false once shut down.
	template <typename F>
	bool post(F&& fn)
	{
		std::lock_guard<std::mutex> lock(mu_);
		if (stopped_) {
			return false;
		}
		asio::post(*io_, std::forward<F>(fn));
		return true;
	}

	void shutdown(std::function<void()> closeAll)
	{
		{
			std::lock_guard<std::mutex> lock(mu_);
			if (stopped_) {
				return;
			}
			stopped_ = true;
			asio::post(*io_, [closeAll]() {
				closeAll();
			});
			auto io = io_;
			asio::post(*io_, [io]() {
				io->stop();
			});
		}
		guard_.reset();
		if (thread_.joinable()) {
			if (thread_.get_id() == std::this_thread::get_id()) {
				// Shut down from a callback on the I/O thread itself: it cannot
				// join itself; the loop exits once this handler returns.
				thread_.detach();
				return;
			}
			thread_.join();
		}
		drainIoContext(*io_);
	}

private:
	std::mutex mu_;
	bool stopped_ = false;
	std::shared_ptr<asio::io_context> io_;
	std::unique_ptr<asio::executor_work_guard<asio::io_context::executor_type>> guard_;
	std::thread thread_;
};

// PendingConnect is an in-flight connect attempt. Transport shutdown aborts the
// pending attempts on the I/O thread so their callers do not wait on handlers
// that would never run.
struct PendingConnect {
	virtual ~PendingConnect() = default;
	virtual void abort() = 0; // I/O thread only
};

class PendingConnects {
public:
	void add(const std::shared_ptr<PendingConnect>& p)
	{
		std::lock_guard<std::mutex> lock(mu_);
		if (list_.size() >= 16) {
			std::vector<std::weak_ptr<PendingConnect>> live;
			for (auto& w : list_) {
				if (!w.expired()) {
					live.push_back(w);
				}
			}
			list_.swap(live);
		}
		list_.push_back(p);
	}

	void abortAll()
	{
		std::vector<std::shared_ptr<PendingConnect>> live;
		{
			std::lock_guard<std::mutex> lock(mu_);
			for (auto& w : list_) {
				if (auto p = w.lock()) {
					live.push_back(std::move(p));
				}
			}
			list_.clear();
		}
		for (auto& p : live) {
			p->abort();
		}
	}

private:
	std::mutex mu_;
	std::vector<std::weak_ptr<PendingConnect>> list_;
};

// waitForConnect waits for a connect attempt's result. The attempt's own timer
// completes it by the deadline; the slack only guards against the loop being
// stopped underneath it. Returns false on timeout.
template <typename Future>
inline bool waitForConnect(Future& future, std::chrono::steady_clock::time_point deadline)
{
	if (deadline == (std::chrono::steady_clock::time_point::max)()) {
		future.wait(); // no timeout; transport shutdown aborts the attempt
		return true;
	}
	return future.wait_until(scg::rpc::addSaturating(deadline, std::chrono::seconds(5))) == std::future_status::ready;
}

// connectError converts a connect failure into an Error.
inline error::Error connectError(const std::error_code& ec)
{
	if (ec == asio::error::timed_out) {
		return error::Error("Connection timed out");
	}
	if (ec == asio::error::operation_aborted) {
		return error::Error("Connection aborted: transport shut down");
	}
	return error::Error(ec.message());
}

} // namespace detail
} // namespace tcp
} // namespace scg
