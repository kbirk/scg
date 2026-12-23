// RPC runtime behaviour that needs no network: the tests drive one side through
// in-memory connections and decide exactly what arrives and when.

#include "fake_transport.h"

#include "scg/worker_pool.h"

#include <deque>
#include <optional>
#include <set>

namespace {

using std::chrono::milliseconds;
using sysclock = std::chrono::system_clock;

// HookedPing runs a function as the ping handler.
class HookedPing : public pingpong::PingPongServer {
public:
	explicit HookedPing(std::function<void(const scg::context::Context&)> handler) : handler_(std::move(handler)) {}

	std::pair<pingpong::PongResponse, scg::error::Error> ping(const scg::context::Context& ctx, const pingpong::PingRequest&) override {
		handler_(ctx);
		return std::make_pair(pingpong::PongResponse(), nullptr);
	}

private:
	std::function<void(const scg::context::Context&)> handler_;
};

std::function<void(scg::rpc::Server*)> pingService(std::function<void(const scg::context::Context&)> handler) {
	return [handler](scg::rpc::Server* s) { pingpong::registerPingPongServer(s, std::make_shared<HookedPing>(handler)); };
}

scg::context::Context named(const std::string& name) {
	scg::context::Context ctx;
	ctx.put("name", name);
	return ctx;
}

std::string nameOf(const scg::context::Context& ctx) {
	std::string name;
	(void)ctx.get(name, "name");
	return name;
}

std::vector<uint8_t> cancelRequestFrame(uint64_t requestID) {
	return scg::rpc::serializeStreamClose(requestID, scg::rpc::REQUEST_CANCELLED, "request cancelled by client");
}

std::vector<uint8_t> encode(const scg::context::Context& ctx) {
	scg::serialize::Writer w(64);
	w.write(ctx);
	return w.bytes();
}

scg::context::Context decode(const std::vector<uint8_t>& bytes) {
	scg::context::Context ctx;
	scg::serialize::ReaderView r(bytes);
	TEST_CHECK(!r.read(ctx));
	return ctx;
}

// millisLeft returns the time until ctx's deadline (which it must have).
int64_t millisLeft(const scg::context::Context& ctx) {
	TEST_CHECK(ctx.hasDeadline());
	return std::chrono::duration_cast<milliseconds>(ctx.getDeadline() - sysclock::now()).count();
}

std::map<uint64_t, std::string> replies(const std::shared_ptr<FakeConnection>& conn) {
	std::map<uint64_t, std::string> out;
	for (const auto& frame : conn->sent()) {
		auto reply = parseReply(frame);
		out[reply.requestID] = reply.message;
	}
	return out;
}

} // namespace

// ============================================================================
// WorkerPool
// ============================================================================

void test_worker_pool() {
	using Task = std::function<void()>;
	auto run = [](Task& task) { task(); };

	// One thread runs tasks in order, and join() waits for all of them.
	{
		std::vector<int> order;
		scg::rpc::WorkerPool<Task> pool(1, run);
		for (int i = 0; i < 1000; i++) {
			pool.post([&order, i]() { order.push_back(i); });
		}
		pool.join();
		TEST_CHECK(order.size() == 1000);
		TEST_CHECK(std::is_sorted(order.begin(), order.end()));
	}

	// Tasks that block get every thread, whether the pool was idle or not: none of
	// these can finish until all of them are running.
	{
		const int threads = 16;
		scg::rpc::WorkerPool<Task> pool(threads, run);
		for (int round = 0; round < 50; round++) {
			auto started = std::make_shared<std::atomic<int>>(0);
			auto finished = std::make_shared<std::atomic<int>>(0);
			for (int i = 0; i < threads; i++) {
				pool.post([=]() {
					(*started)++;
					waitFor([&]() { return *started == threads; }, 5000);
					(*finished)++;
				});
			}
			if (!waitFor([&]() { return *finished == threads; }, 10000) || *started != threads) {
				TEST_CHECK_(false, "round %d: %d of %d blocking tasks ran", round, started->load(), threads);
				break;
			}
		}
	}

	// No task is lost or stuck when several threads post while workers go to sleep
	// and wake up.
	{
		std::atomic<int> ran{0};
		scg::rpc::WorkerPool<Task> pool(4, run);
		std::vector<std::thread> posters;
		for (int p = 0; p < 4; p++) {
			posters.emplace_back([&]() {
				for (int i = 0; i < 5000; i++) {
					pool.post([&ran]() { ran++; });
					if (i % 64 == 0) {
						std::this_thread::sleep_for(std::chrono::microseconds(50));
					}
				}
			});
		}
		for (auto& t : posters) {
			t.join();
		}
		TEST_CHECK(waitFor([&]() { return ran == 20000; }, 5000));
		TEST_MSG("%d of 20000 tasks ran", ran.load());
	}
}

// ============================================================================
// Deadlines and cancellation
// ============================================================================

// Pins the wire format of a deadline, which the Go runtime shares, and checks
// that values no peer of ours sends do no harm.
void test_context_deadline_encoding() {
	TEST_CHECK(std::string(scg::context::TIMEOUT_KEY) == "scg-timeout");

	auto received = [](const std::vector<uint8_t>& value) {
		scg::context::Context ctx;
		ctx.put("other", "kept");
		ctx.put("scg-timeout", value);
		auto out = decode(encode(ctx));
		std::string other;
		std::vector<uint8_t> raw;
		TEST_CHECK(!out.get(other, "other") && other == "kept");
		TEST_CHECK(out.get(raw, "scg-timeout") != nullptr); // not visible to the service
		return out;
	};
	auto threeSeconds = received({0xc0, 0xc6, 0x2d, 0, 0, 0, 0, 0});
	auto left = millisLeft(threeSeconds);
	TEST_CHECK(left > 2500 && left <= 3000);
	TEST_MSG("%lld ms left", (long long)left);

	using Bytes = std::vector<uint8_t>;
	for (const auto& bad : {Bytes{}, Bytes{1, 2, 3}, Bytes(9), Bytes(8), Bytes(8, 0xff), Bytes{0, 0, 0, 0, 0, 0, 0, 0x80}}) {
		TEST_CHECK(!received(bad).hasDeadline());
	}

	// What forSending() adds is read back, and nothing is added without a deadline.
	auto plain = named("x");
	TEST_CHECK(encode(plain.forSending(true, 0)) == encode(plain));
	auto limited = named("x");
	limited.setDeadline(sysclock::now() + std::chrono::minutes(1));
	auto out = decode(encode(limited.forSending(true, 0)));
	left = millisLeft(out);
	TEST_CHECK(left > 55000 && left <= 60000);
	TEST_CHECK(nameOf(out) == "x");
	TEST_CHECK(!out.isCancelled());

	// A deadline in the past still counts as one; one at the end of time as none.
	limited.setDeadline(sysclock::now() - std::chrono::hours(1));
	TEST_CHECK(limited.isCancelled());
	TEST_CHECK(decode(encode(limited.forSending(true, 0))).hasDeadline());
	limited.setDeadline((sysclock::time_point::max)());
	TEST_CHECK(!limited.isCancelled());
	(void)decode(encode(limited.forSending(true, 0))); // must not overflow

	// The reserved key is not sent on behalf of the application.
	scg::context::Context reserved;
	reserved.put("scg-timeout", Bytes(8, 1));
	TEST_CHECK(encode(reserved.forSending(true, 0)) == encode(scg::context::Context()));
}

// The client sends a call's deadline as the time left when the request is sent,
// not when the call began.
void test_client_sends_deadline() {
	auto transport = std::make_shared<FakeClientTransport>();
	transport->connectTime = milliseconds(300);
	scg::rpc::ClientConfig cfg;
	cfg.transport = transport;
	auto client = std::make_shared<scg::rpc::Client>(cfg);
	pingpong::PingPongClient pp(client);

	auto sentContext = [&](size_t n) {
		auto frames = transport->conn->sent();
		TEST_ASSERT(frames.size() == n);
		scg::serialize::ReaderView r(frames.back());
		std::array<uint8_t, 16> prefix;
		scg::context::Context ctx;
		TEST_CHECK(!r.read(prefix));
		TEST_CHECK(prefix == scg::rpc::REQUEST_PREFIX);
		TEST_CHECK(!r.read(ctx));
		return ctx;
	};

	auto ctx = named("x");
	ctx.setDeadline(sysclock::now() + milliseconds(600));
	auto start = sysclock::now();
	TEST_CHECK(pp.ping(ctx, pingpong::PingRequest()).second.message() == "Request timed out");
	auto sent = sentContext(1);
	TEST_CHECK(nameOf(sent) == "x");
	auto timeout = millisLeft(sent);
	TEST_CHECK(timeout > 0 && timeout <= 310);
	TEST_MSG("%lld ms sent after spending 300 of 600 ms connecting", (long long)timeout);
	TEST_CHECK(sysclock::now() - start < std::chrono::seconds(5));

	// The server, which knows the deadline, may be quicker to notice that it has
	// passed than the client.
	transport->conn->onSend = [&]() {
		std::this_thread::sleep_for(milliseconds(60));
		uint64_t id = 0;
		auto frame = transport->conn->sent().back();
		scg::serialize::ReaderView r(frame);
		std::array<uint8_t, 16> prefix;
		scg::context::Context sentCtx;
		TEST_CHECK(!r.read(prefix) && !r.read(sentCtx) && !r.read(id));
		transport->conn->deliver(scg::rpc::respondWithError(id, scg::error::Error("query failed")));
	};
	ctx.setDeadline(sysclock::now() + milliseconds(50));
	TEST_CHECK(pp.ping(ctx, pingpong::PingRequest()).second.message() == "Request timed out");
	ctx.setDeadline(sysclock::now() + std::chrono::minutes(1)); // in time: passed on
	TEST_CHECK(pp.ping(ctx, pingpong::PingRequest()).second.message() == "query failed");
	transport->conn->onSend = nullptr;

	// Without one, none is sent.
	std::thread waiter([&]() {
		scg::context::Context none;
		(void)pp.ping(none, pingpong::PingRequest());
	});
	TEST_CHECK(waitFor([&]() { return transport->conn->sent().size() == 4; }, 3000));
	TEST_CHECK(!sentContext(4).hasDeadline());
	client->disconnect(); // fails the call
	waiter.join();
}

// Handlers see the caller's deadline, and see that the caller has gone: by
// cancelling, by running out of time, or by disconnecting.
void test_request_end_reaches_handler() {
	std::mutex mu;
	std::map<std::string, scg::context::Context> seen;
	std::set<std::string> ended;
	std::atomic<bool> release{false};
	FakeServer fake(pingService([&](const scg::context::Context& ctx) {
		auto name = nameOf(ctx);
		{
			std::lock_guard<std::mutex> lock(mu);
			seen[name] = ctx;
		}
		scg::context::Context copy = ctx; // what a handler passes on
		if (waitFor([&]() { return copy.isCancelled() || release; }, 5000) && ctx.isCancelled()) {
			std::lock_guard<std::mutex> lock(mu);
			ended.insert(name);
		}
	}), [](scg::rpc::ServerConfig& cfg) { cfg.workerThreads = 4; });
	auto running = [&](size_t n) {
		return waitFor([&]() { std::lock_guard<std::mutex> lock(mu); return seen.size() == n; }, 3000);
	};
	auto hasEnded = [&](const std::string& name) {
		std::lock_guard<std::mutex> lock(mu);
		return ended.count(name) == 1;
	};

	auto expiring = named("expires");
	expiring.setDeadline(sysclock::now() + milliseconds(100));
	fake.conn->deliver(pingRequest(1, named("cancelled")));
	fake.conn->deliver(pingRequest(2, named("bystander")));
	fake.conn->deliver(pingRequest(3, expiring));
	TEST_CHECK(running(3));
	{
		std::lock_guard<std::mutex> lock(mu);
		TEST_CHECK(!seen["cancelled"].hasDeadline());
		TEST_CHECK(seen["expires"].hasDeadline());
	}
	TEST_CHECK(waitFor([&]() { return hasEnded("expires"); }, 3000));

	fake.conn->deliver(cancelRequestFrame(99)); // no such request
	TEST_CHECK(!hasEnded("cancelled"));
	fake.conn->deliver(cancelRequestFrame(1));
	TEST_CHECK(waitFor([&]() { return hasEnded("cancelled"); }, 3000));
	std::this_thread::sleep_for(milliseconds(50));
	TEST_CHECK(!hasEnded("bystander"));

	fake.conn->closed();
	TEST_CHECK(waitFor([&]() { return hasEnded("bystander"); }, 3000));
	release = true;
}

// A request that was cancelled, expired or lost its connection while queued never
// reaches the handler.
void test_abandoned_request_is_not_run() {
	std::mutex mu;
	std::vector<std::string> ran;
	std::atomic<bool> release{false};
	FakeServer fake(pingService([&](const scg::context::Context& ctx) {
		{
			std::lock_guard<std::mutex> lock(mu);
			ran.push_back(nameOf(ctx));
		}
		waitFor([&]() { return release.load(); }, 5000);
	}), [](scg::rpc::ServerConfig& cfg) { cfg.workerThreads = 1; });
	auto ranCount = [&]() { std::lock_guard<std::mutex> lock(mu); return ran.size(); };

	auto expiring = named("expires");
	expiring.setDeadline(sysclock::now() + milliseconds(50));
	fake.conn->deliver(pingRequest(1, named("first")));
	TEST_CHECK(waitFor([&]() { return ranCount() == 1; }, 3000));
	fake.conn->deliver(pingRequest(2, named("cancelled")));
	fake.conn->deliver(pingRequest(3, expiring));
	fake.conn->deliver(pingRequest(4, named("last")));
	fake.conn->deliver(cancelRequestFrame(2));
	std::this_thread::sleep_for(milliseconds(100));
	release = true;
	TEST_CHECK(waitFor([&]() { return fake.conn->sent().size() == 4; }, 3000));
	auto got = replies(fake.conn);
	TEST_CHECK(got[1].empty() && got[4].empty());
	TEST_CHECK(got[2] == "request cancelled by client");
	TEST_CHECK(got[3] == "request deadline exceeded");
	{
		std::lock_guard<std::mutex> lock(mu);
		TEST_CHECK((ran == std::vector<std::string>{"first", "last"}));
	}

	release = false;
	fake.conn->deliver(pingRequest(5, named("running")));
	TEST_CHECK(waitFor([&]() { return ranCount() == 3; }, 3000));
	fake.conn->deliver(pingRequest(6, named("disconnected")));
	fake.conn->closed();
	release = true;
	TEST_CHECK(waitFor([&]() { return fake.conn->sent().size() == 6; }, 3000));
	TEST_CHECK(ranCount() == 3);
	TEST_CHECK(fake.errors == 0);
	TEST_MSG("%d errors reported", fake.errors.load());
}

// A stream's context reports that the stream has ended, which is how a handler
// that only sends can notice. A cancellation meant for a request with the same id
// does not touch it.
void test_stream_context_ends_with_stream() {
	std::atomic<int> ended{0};
	auto chat = std::make_shared<HookedChat>([&](int, HookedChat::Stream stream) -> scg::error::Error {
		if (waitFor([&]() { return stream->context().isCancelled(); }, 5000)) {
			ended++;
		}
		return nullptr;
	});
	FakeServer fake([&](scg::rpc::Server* s) { pingpong::registerChatServer(s, chat); },
		[](scg::rpc::ServerConfig& cfg) { cfg.streamRecvBufferSize = 2; });
	auto open = [&](uint64_t id) {
		fake.conn->deliver(scg::rpc::serializeStreamOpen(scg::context::Context(), id, pingpong::chatServerID, pingpong::chatServer_ConnectID));
	};

	open(1);
	fake.conn->deliver(cancelRequestFrame(1));
	std::this_thread::sleep_for(milliseconds(50));
	TEST_CHECK(ended == 0 && chat->running == 1);
	fake.conn->deliver(scg::rpc::serializeStreamClose(1, scg::rpc::STREAM_STATUS_ERROR, ""));
	TEST_CHECK(waitFor([&]() { return ended == 1; }, 3000));

	open(2);
	for (int i = 0; i < 3; i++) {
		fake.conn->deliver(scg::rpc::serializeStreamMessage(2, pingpong::ChatMessage()));
	}
	TEST_CHECK(waitFor([&]() { return ended == 2; }, 3000)); // the buffer overflowed

	open(3);
	TEST_CHECK(waitFor([&]() { return chat->started == 3; }, 3000));
	fake.conn->closed();
	TEST_CHECK(waitFor([&]() { return ended == 3; }, 3000));
}

// ============================================================================
// Stream receive buffers
// ============================================================================

// The buffer is bounded in bytes as well as messages, but always takes one
// message, so a limit below the size of a message only prevents buffering.
void test_stream_queue_bounds_bytes() {
	auto message = [](size_t size) { return scg::serialize::Reader(std::vector<uint8_t>(size)); };
	auto pop = [](scg::rpc::StreamRecvQueue& q) {
		scg::serialize::Reader r{std::vector<uint8_t>()};
		scg::error::Error err;
		return q.tryRecv(r, err) == scg::rpc::StreamRecvState::Message;
	};
	{
		scg::rpc::StreamRecvQueue q(100, 100);
		TEST_CHECK(!q.deliver(message(1000))); // empty: any size
		TEST_CHECK(pop(q));
		TEST_CHECK(!q.deliver(message(60)));
		TEST_CHECK(!q.deliver(message(40))); // exactly at the bound
		TEST_CHECK(pop(q));
		TEST_CHECK(!q.deliver(message(60))); // reading makes room
		TEST_CHECK(q.deliver(message(1)));
		TEST_CHECK(q.isDead());
		TEST_CHECK(pop(q) && pop(q) && !pop(q)); // what was buffered is still delivered
	}
	{
		// Only what is left to read counts: the readers arrive part-read.
		scg::rpc::StreamRecvQueue q(100, 100);
		auto part = message(150);
		std::vector<uint8_t> skipped(100);
		TEST_CHECK(!part.readBytes(skipped.data(), 100));
		TEST_CHECK(!q.deliver(message(50)));
		TEST_CHECK(!q.deliver(std::move(part)));
		TEST_CHECK(pop(q) && pop(q));
		TEST_CHECK(!q.deliver(message(100)));
	}
	TEST_CHECK(scg::rpc::streamRecvBufferBytesOrDefault(0) == size_t(64) << 20);
}

// Both ends apply their configured limit and tell the peer.
void test_stream_byte_limit_is_configurable() {
	pingpong::ChatMessage big;
	big.text = std::string(700, 'x');
	auto closeMessage = [](const std::vector<uint8_t>& frame) {
		scg::serialize::ReaderView r(frame);
		std::array<uint8_t, 16> prefix;
		uint64_t id = 0;
		uint8_t kind = 0;
		uint8_t status = 0;
		std::string message;
		TEST_CHECK(!r.read(prefix) && !r.read(id) && !r.read(kind));
		if (kind != scg::rpc::STREAM_FRAME_CLOSE || r.read(status) || r.read(message)) {
			return std::string("not a CLOSE");
		}
		return message;
	};

	{
		std::atomic<bool> release{false};
		auto chat = std::make_shared<HookedChat>([&](int, HookedChat::Stream) -> scg::error::Error {
			waitFor([&]() { return release.load(); }, 5000);
			return nullptr;
		});
		FakeServer fake([&](scg::rpc::Server* s) { pingpong::registerChatServer(s, chat); },
			[](scg::rpc::ServerConfig& cfg) { cfg.streamRecvBufferBytes = 1000; });
		fake.conn->deliver(scg::rpc::serializeStreamOpen(scg::context::Context(), 1, pingpong::chatServerID, pingpong::chatServer_ConnectID));
		fake.conn->deliver(scg::rpc::serializeStreamMessage(1, big));
		TEST_CHECK(fake.conn->sent().empty());
		fake.conn->deliver(scg::rpc::serializeStreamMessage(1, big));
		auto sent = fake.conn->sent();
		TEST_CHECK(sent.size() == 1 && closeMessage(sent[0]) == "stream receive buffer overflow");
		release = true;
	}
	{
		auto transport = std::make_shared<FakeClientTransport>();
		scg::rpc::ClientConfig cfg;
		cfg.transport = transport;
		cfg.streamRecvBufferBytes = 1000;
		scg::rpc::Client client(cfg);
		auto opened = client.openStream(scg::context::Context(), 1, 1);
		TEST_ASSERT(opened.first != nullptr);
		auto id = opened.first->streamID();
		transport->conn->deliver(scg::rpc::serializeStreamMessage(id, big));
		TEST_CHECK(transport->conn->sent().size() == 1); // the OPEN
		transport->conn->deliver(scg::rpc::serializeStreamMessage(id, big));
		auto sent = transport->conn->sent();
		TEST_CHECK(sent.size() == 2 && closeMessage(sent[1]) == "stream receive buffer overflow");
	}
}

// ============================================================================
// Registration
// ============================================================================

// Services and middleware can be added while requests are being served; requests
// that arrive afterwards see them.
void test_registration_while_serving() {
	std::atomic<int> served{0};
	FakeServer fake(pingService([&](const scg::context::Context&) { served++; }));
	std::atomic<bool> stop{false};
	std::thread caller([&]() {
		for (uint64_t id = 1; !stop; id++) {
			fake.conn->deliver(pingRequest(id, scg::context::Context()));
			std::this_thread::sleep_for(std::chrono::microseconds(20));
		}
	});
	std::atomic<int> passed{0};
	for (int i = 0; i < 100; i++) {
		fake.server->addMiddleware([&passed, i](scg::context::Context& ctx, const scg::type::Message& req, scg::middleware::Handler next) {
			if (i == 99) {
				passed++;
			}
			return next(ctx, req);
		});
		fake.server->registerService(1000 + i, "extra", nullptr);
		std::this_thread::sleep_for(std::chrono::microseconds(100));
	}
	TEST_CHECK(waitFor([&]() { return passed > 0; }, 3000));
	stop = true;
	caller.join();
	TEST_CHECK(served > 0);
}

// helper method to reduce redundant test typing
#define TEST(x) {#x, x}

TEST_LIST = {
	TEST(test_worker_pool),
	TEST(test_context_deadline_encoding),
	TEST(test_client_sends_deadline),
	TEST(test_request_end_reaches_handler),
	TEST(test_abandoned_request_is_not_run),
	TEST(test_stream_context_ends_with_stream),
	TEST(test_stream_queue_bounds_bytes),
	TEST(test_stream_byte_limit_is_configurable),
	TEST(test_registration_while_serving),
	{ NULL, NULL }
};
