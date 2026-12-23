#pragma once

// Test-only: connections and a server transport that live in memory, plus
// helpers to build and read frames, so a test can control exactly what each side
// sends and when.

#include "test_suite.h"

#include <array>
#include <atomic>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// HookedChat runs a function as the Connect handler, passing the 1-based number
// of the stream.
class HookedChat : public ChatServerImpl {
public:
	using Stream = std::shared_ptr<pingpong::Chat_ConnectStreamServer>;

	explicit HookedChat(std::function<scg::error::Error(int, Stream)> handler) : handler_(std::move(handler)) {}

	scg::error::Error connect(Stream stream) override {
		struct Running {
			std::atomic<int>& n;
			explicit Running(std::atomic<int>& count) : n(count) { n++; }
			~Running() { n--; }
		} scope(running);
		return handler_(++started, stream);
	}

	std::atomic<int> started{0};
	std::atomic<int> running{0};

private:
	std::function<scg::error::Error(int, Stream)> handler_;
};

// pingRequest encodes a unary ping sent with the given context.
inline std::vector<uint8_t> pingRequest(uint64_t requestID, const scg::context::Context& ctx) {
	scg::serialize::Writer w(64);
	w.write(scg::rpc::REQUEST_PREFIX);
	w.write(ctx.forSending(true, 0));
	w.write(requestID);
	w.write(pingpong::pingPongServerID);
	w.write(pingpong::pingPongServer_PingID);
	w.write(pingpong::PingRequest());
	return w.bytes();
}

// pingRequest encodes a unary ping whose context carries one metadata entry.
inline std::vector<uint8_t> pingRequest(uint64_t requestID, const std::string& key, const std::string& value) {
	scg::context::Context ctx;
	ctx.put(key, value);
	return pingRequest(requestID, ctx);
}

struct UnaryReply {
	uint64_t requestID = 0;
	uint8_t type = 0;
	std::string message;
	uint8_t code = 0; // 0 = none
};

inline UnaryReply parseReply(const std::vector<uint8_t>& frame) {
	UnaryReply reply;
	scg::serialize::ReaderView reader(frame);
	std::array<uint8_t, 16> prefix;
	TEST_CHECK(!scg::serialize::deserialize(prefix, reader));
	TEST_CHECK(prefix == scg::rpc::RESPONSE_PREFIX);
	TEST_CHECK(!scg::serialize::deserialize(reply.requestID, reader));
	TEST_CHECK(!scg::serialize::deserialize(reply.type, reader));
	if (reply.type == scg::rpc::ERROR_RESPONSE) {
		TEST_CHECK(!scg::serialize::deserialize(reply.message, reader));
		uint8_t code = 0;
		if (!scg::serialize::deserialize(code, reader)) {
			reply.code = code;
		}
	}
	return reply;
}

// FakeConnection records what the server sends and lets the test deliver frames.
class FakeConnection : public scg::rpc::Connection {
public:
	scg::error::Error send(const std::vector<uint8_t>& data) override {
		{
			std::lock_guard<std::mutex> lock(mu_);
			sent_.push_back(data);
		}
		if (onSend) {
			onSend();
		}
		return nullptr;
	}
	void setMessageHandler(std::function<void(const std::vector<uint8_t>&)> handler) override { deliver = handler; }
	void setFailHandler(std::function<void(const scg::error::Error&)>) override {}
	void setCloseHandler(std::function<void()> handler) override { closed = handler; }
	scg::error::Error close() override { return nullptr; }

	std::vector<std::vector<uint8_t>> sent() {
		std::lock_guard<std::mutex> lock(mu_);
		return sent_;
	}

	std::function<void(const std::vector<uint8_t>&)> deliver;
	std::function<void()> closed; // reports that the peer closed the connection
	std::function<void()> onSend; // optional: runs as part of each send

private:
	std::mutex mu_;
	std::vector<std::vector<uint8_t>> sent_;
};

// FakeServerTransport hands the server connections made by the test. Stopping it
// leaves them open, so replies sent during a shutdown can be seen.
class FakeServerTransport : public scg::rpc::ServerTransport {
public:
	scg::error::Error startListening() override { return nullptr; }
	void setOnConnection(std::function<void(std::shared_ptr<scg::rpc::Connection>)> handler) override { accept = handler; }
	void runEventLoop() override { stopped_.get_future().wait(); }
	void stop() override { stopped_.set_value(); }

	std::function<void(std::shared_ptr<scg::rpc::Connection>)> accept;

private:
	std::promise<void> stopped_;
};

// FakeClientTransport connects a client to one FakeConnection.
class FakeClientTransport : public scg::rpc::ClientTransport {
public:
	std::pair<std::shared_ptr<scg::rpc::Connection>, scg::error::Error> connect() override {
		std::this_thread::sleep_for(connectTime);
		return {conn, nullptr};
	}
	void shutdown() override {}

	std::shared_ptr<FakeConnection> conn = std::make_shared<FakeConnection>();
	std::chrono::milliseconds connectTime{0};
};

// FakeServer is a running server with one connection, which the test drives.
struct FakeServer {
	explicit FakeServer(std::function<void(scg::rpc::Server*)> registerServices, std::function<void(scg::rpc::ServerConfig&)> configure = nullptr) {
		auto transport = std::make_shared<FakeServerTransport>();
		scg::rpc::ServerConfig cfg;
		cfg.transport = transport;
		cfg.errorHandler = [this](const scg::error::Error&) { errors++; };
		if (configure) {
			configure(cfg);
		}
		server = std::make_shared<scg::rpc::Server>(cfg);
		registerServices(server.get());
		TEST_CHECK(!server->start());
		transport->accept(conn);
	}
	~FakeServer() { server->shutdown(); }

	std::atomic<int> errors{0};
	std::shared_ptr<scg::rpc::Server> server;
	std::shared_ptr<FakeConnection> conn = std::make_shared<FakeConnection>();
};

// shutdownWithin reports whether server->shutdown() returns in time. It runs on
// a detached thread, so a regression fails the test instead of hanging the run.
inline bool shutdownWithin(std::shared_ptr<scg::rpc::Server> server, int timeoutMs) {
	auto done = std::make_shared<std::atomic<bool>>(false);
	std::thread([server, done]() {
		server->shutdown();
		*done = true;
	}).detach();
	return waitFor([done]() { return done->load(); }, timeoutMs);
}
