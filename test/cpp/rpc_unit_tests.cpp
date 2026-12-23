// RPC runtime behaviour that needs no network: the tests drive one side through
// in-memory connections and decide exactly what arrives and when.

#include "fake_transport.h"

#include "scg/tcp/connection.h"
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
// Schema fingerprints
// ============================================================================

namespace {

constexpr uint64_t PING_SCHEMA = 0x97a911d1e7131404ULL;    // as generated, see checkSchema in pingpong.h
constexpr uint64_t CONNECT_SCHEMA = 0x4922b46d3b99d728ULL; // likewise

std::vector<uint8_t> pingRequestWithSchema(uint64_t requestID, uint64_t schema) {
	auto ctx = named("x").forSending(false, schema);
	scg::serialize::Writer w(64);
	w.write(scg::rpc::REQUEST_PREFIX);
	w.write(ctx);
	w.write(requestID);
	w.write(pingpong::pingPongServerID);
	w.write(pingpong::pingPongServer_PingID);
	w.write(pingpong::PingRequest());
	return w.bytes();
}

std::vector<uint8_t> openWithSchema(uint64_t streamID, uint64_t schema) {
	return scg::rpc::serializeStreamOpen(scg::context::Context().forSending(false, schema), streamID, pingpong::chatServerID, pingpong::chatServer_ConnectID);
}

// EncodingHook is a message without content that runs a function when encoded.
struct EncodingHook {
	std::function<void()> hook;

	friend uint32_t bit_size(const EncodingHook&) { return 0; }
	template <typename WriterType>
	friend void serialize(WriterType&, const EncodingHook& msg) { msg.hook(); }
};

struct StreamEnd {
	uint64_t streamID = 0;
	uint8_t status = 0xff;
	std::string message;
};

StreamEnd parseClose(const std::vector<uint8_t>& frame) {
	StreamEnd end;
	scg::serialize::ReaderView r(frame);
	std::array<uint8_t, 16> prefix;
	uint8_t kind = 0;
	TEST_CHECK(!r.read(prefix) && prefix == scg::rpc::STREAM_PREFIX);
	TEST_CHECK(!r.read(end.streamID) && !r.read(kind) && kind == scg::rpc::STREAM_FRAME_CLOSE);
	TEST_CHECK(!r.read(end.status) && !r.read(end.message));
	return end;
}

} // namespace

// Pins the wire format of a fingerprint, which the Go runtime shares.
void test_schema_encoding() {
	TEST_CHECK(std::string(scg::context::SCHEMA_KEY) == "scg-schema");
	TEST_CHECK(scg::rpc::ERROR_CODE_SCHEMA_MISMATCH == 4);

	using Bytes = std::vector<uint8_t>;
	auto received = [](const Bytes& value) {
		scg::context::Context ctx = named("kept");
		ctx.put("scg-schema", value);
		auto out = decode(encode(ctx));
		Bytes raw;
		TEST_CHECK(nameOf(out) == "kept");
		TEST_CHECK(out.get(raw, "scg-schema") != nullptr); // not visible to the service
		return out.schema();
	};
	TEST_CHECK(received({8, 7, 6, 5, 4, 3, 2, 1}) == 0x0102030405060708ULL);
	for (const auto& bad : {Bytes{}, Bytes(7, 1), Bytes(9, 1)}) {
		TEST_CHECK(received(bad) == 0);
	}

	// The reserved key is only sent on behalf of the runtime, and one received is
	// not passed on with a handler's own calls.
	auto ctx = named("x");
	TEST_CHECK(decode(encode(ctx.forSending(true, 5))).schema() == 5);
	TEST_CHECK(encode(decode(encode(ctx.forSending(true, 5))).forSending(true, 0)) == encode(ctx));
	ctx.put("scg-schema", Bytes(8, 1));
	TEST_CHECK(encode(ctx.forSending(true, 0)) == encode(named("x")));
}

// A server answers a call from a client generated from other definitions with an
// error of its own, and does not run the handler.
void test_schema_mismatch_is_rejected() {
	for (bool allow : {false, true}) {
		std::atomic<int> pings{0};
		auto chat = std::make_shared<HookedChat>([](int, HookedChat::Stream) { return scg::error::Error(); });
		FakeServer fake([&](scg::rpc::Server* s) {
			pingService([&](const scg::context::Context&) { pings++; })(s);
			pingpong::registerChatServer(s, chat);
		}, [&](scg::rpc::ServerConfig& cfg) { cfg.allowSchemaMismatch = allow; });
		size_t frames = 0;
		auto reply = [&](const std::vector<uint8_t>& frame) {
			fake.conn->deliver(frame);
			frames++;
			TEST_ASSERT(waitFor([&]() { return fake.conn->sent().size() == frames; }, 3000));
			return fake.conn->sent().back();
		};

		auto ping = parseReply(reply(pingRequestWithSchema(1, PING_SCHEMA + 1)));
		auto close = parseClose(reply(openWithSchema(2, CONNECT_SCHEMA + 1)));
		TEST_CHECK(ping.requestID == 1 && close.streamID == 2);
		if (allow) {
			TEST_CHECK(ping.type == scg::rpc::MESSAGE_RESPONSE);
			TEST_CHECK(close.status == scg::rpc::STREAM_STATUS_OK);
			TEST_CHECK(pings == 1 && chat->started == 1);
			continue;
		}
		TEST_CHECK(ping.code == scg::rpc::ERROR_CODE_SCHEMA_MISMATCH);
		TEST_CHECK(contains(ping.message, "schema mismatch") && contains(ping.message, "PingPong.Ping"));
		TEST_MSG("%s", ping.message.c_str());
		TEST_CHECK(close.status == scg::rpc::ERROR_CODE_SCHEMA_MISMATCH);
		TEST_CHECK(contains(close.message, "schema mismatch") && contains(close.message, "Chat.Connect"));
		TEST_MSG("%s", close.message.c_str());
		TEST_CHECK(pings == 0 && chat->started == 0);

		// The connection still serves callers that agree, and those that predate
		// fingerprints.
		int served = 0;
		for (uint64_t schema : {PING_SCHEMA, uint64_t(0)}) {
			TEST_CHECK(parseReply(reply(pingRequestWithSchema(3, schema))).type == scg::rpc::MESSAGE_RESPONSE);
			TEST_CHECK(pings == ++served);
		}
		served = 0;
		for (uint64_t schema : {CONNECT_SCHEMA, uint64_t(0)}) {
			TEST_CHECK(parseClose(reply(openWithSchema(4 + served, schema))).status == scg::rpc::STREAM_STATUS_OK);
			TEST_CHECK(chat->started == ++served);
		}
	}
}

// A handler's own error does not end a stream with a status that has a meaning of
// its own.
void test_stream_handler_error_has_plain_status() {
	auto chat = std::make_shared<HookedChat>([](int, HookedChat::Stream) { return scg::error::Error("schema mismatch: elsewhere"); });
	FakeServer fake([&](scg::rpc::Server* s) { pingpong::registerChatServer(s, chat); });
	fake.conn->deliver(openWithSchema(1, CONNECT_SCHEMA));
	TEST_ASSERT(waitFor([&]() { return fake.conn->sent().size() == 1; }, 3000));
	auto close = parseClose(fake.conn->sent()[0]);
	TEST_CHECK(close.status == scg::rpc::STREAM_STATUS_ERROR && close.message == "schema mismatch: elsewhere");
}

// A generated client sends a method's fingerprint until the server has answered a
// call that carried it, and again on a new connection.
void test_client_sends_schema_until_accepted() {
	auto transport = std::make_shared<FakeClientTransport>();
	scg::rpc::ClientConfig cfg;
	cfg.transport = transport;
	auto client = std::make_shared<scg::rpc::Client>(cfg);
	pingpong::PingPongClient pp(client);

	// The scripted server answers each request at once, with an error if set.
	std::string failure;
	std::vector<uint64_t> schemas;
	transport->conn->onSend = [&]() {
		auto frame = transport->conn->sent().back();
		scg::serialize::ReaderView r(frame);
		std::array<uint8_t, 16> prefix;
		TEST_CHECK(!r.read(prefix));
		uint64_t id = 0;
		uint8_t kind = 0;
		if (prefix == scg::rpc::STREAM_PREFIX) {
			TEST_CHECK(!r.read(id) && !r.read(kind));
			if (kind != scg::rpc::STREAM_FRAME_OPEN) {
				return;
			}
		}
		scg::context::Context ctx;
		TEST_CHECK(!r.read(ctx));
		schemas.push_back(ctx.schema());
		if (prefix == scg::rpc::REQUEST_PREFIX) {
			TEST_CHECK(!r.read(id));
			transport->conn->deliver(failure.empty()
				? scg::rpc::respondWithMessage(id, pingpong::PongResponse())
				: scg::rpc::respondWithError(id, scg::error::Error(failure)));
		}
	};
	auto ping = [&]() {
		scg::context::Context ctx;
		return pp.ping(ctx, pingpong::PingRequest()).second.message();
	};

	failure = "failed";
	TEST_CHECK(ping() == "failed" && ping() == "failed");
	TEST_CHECK((schemas == std::vector<uint64_t>{PING_SCHEMA, PING_SCHEMA})); // an error does not show that it was accepted
	failure.clear();
	TEST_CHECK(ping().empty() && ping().empty() && ping().empty());
	TEST_CHECK((std::vector<uint64_t>(schemas.begin() + 2, schemas.end()) == std::vector<uint64_t>{PING_SCHEMA, 0, 0}));

	// Each method has its own, and a stream always carries it.
	schemas.clear();
	TEST_CHECK(!client->callWithSchema(scg::context::Context(), pingpong::pingPongID, 12345, 7, pingpong::PingRequest()).second);
	TEST_CHECK(!client->call(scg::context::Context(), pingpong::pingPongID, 12346, pingpong::PingRequest()).second);
	pingpong::ChatClient chat(client);
	TEST_CHECK(!chat.connect(scg::context::Context()).second);
	TEST_CHECK(!chat.connect(scg::context::Context()).second);
	TEST_CHECK((schemas == std::vector<uint64_t>{7, 0, CONNECT_SCHEMA, CONNECT_SCHEMA}));

	// A new connection may lead to another server.
	schemas.clear();
	client->disconnect();
	TEST_CHECK(ping().empty() && ping().empty());
	TEST_CHECK((schemas == std::vector<uint64_t>{PING_SCHEMA, 0}));

	// Also when the connection is replaced while a request is being encoded.
	schemas.clear();
	int encoded = 0;
	EncodingHook reconnecting{[&]() {
		if (++encoded == 1) {
			client->disconnect();
		}
	}};
	TEST_CHECK(!client->callWithSchema(scg::context::Context(), pingpong::pingPongID, pingpong::pingPong_PingID, PING_SCHEMA, reconnecting).second);
	TEST_CHECK((schemas == std::vector<uint64_t>{PING_SCHEMA}));
	client->disconnect();
	transport->conn->onSend = nullptr;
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

// ============================================================================
// TCP framing
// ============================================================================

namespace {

// ScriptedStream stands in for a socket: the test completes each read and write,
// so it sees how frames are grouped.
struct ScriptedStream {
	using executor_type = asio::io_context::executor_type;
	using lowest_layer_type = asio::ip::tcp::socket;

	struct Script {
		std::vector<std::vector<uint8_t>> writes; // one entry per write operation
		std::function<void()> finishWrite;
		std::function<size_t(const std::vector<uint8_t>&)> feed; // completes the pending read
		size_t readSize = 0;                                     // the room it offered
	};

	ScriptedStream(asio::io_context& io, std::shared_ptr<Script> s) : socket(io), script(std::move(s)) {}
	executor_type get_executor() { return static_cast<asio::io_context&>(socket.get_executor().context()).get_executor(); }

	template <typename Buffers, typename Handler>
	void async_write_some(const Buffers& buffers, Handler&& handler) {
		std::vector<uint8_t> bytes;
		for (auto it = asio::buffer_sequence_begin(buffers); it != asio::buffer_sequence_end(buffers); ++it) {
			asio::const_buffer b(*it);
			auto p = static_cast<const uint8_t*>(b.data());
			bytes.insert(bytes.end(), p, p + b.size());
		}
		size_t size = bytes.size();
		script->writes.push_back(std::move(bytes));
		auto h = std::make_shared<std::decay_t<Handler>>(std::forward<Handler>(handler));
		auto executor = asio::get_associated_executor(*h, get_executor());
		script->finishWrite = [h, size, executor]() {
			asio::post(executor, [h, size]() { (*h)(std::error_code(), size); });
		};
	}

	template <typename Buffers, typename Handler>
	void async_read_some(const Buffers& buffers, Handler&& handler) {
		asio::mutable_buffer room(*asio::buffer_sequence_begin(buffers));
		script->readSize = room.size();
		auto h = std::make_shared<std::decay_t<Handler>>(std::forward<Handler>(handler));
		auto executor = asio::get_associated_executor(*h, get_executor());
		script->feed = [h, room, executor](const std::vector<uint8_t>& data) {
			size_t n = (std::min)(room.size(), data.size());
			if (n > 0) {
				std::memcpy(room.data(), data.data(), n);
			}
			asio::post(executor, [h, n]() { (*h)(std::error_code(), n); });
			return n;
		};
	}

	asio::ip::tcp::socket socket;
	std::shared_ptr<Script> script;
};

struct ScriptedOps {
	static asio::ip::tcp::socket& lowest(ScriptedStream& s) { return s.socket; }
	static constexpr size_t coalesceLimit = scg::tcp::detail::PlainStreamOps::coalesceLimit;
	static bool isCleanEof(const asio::error_code& ec) { return ec == asio::error::eof; }
	template <typename Conn>
	static void finishClose(const std::shared_ptr<Conn>& self) { self->closeLowestNow(); }
};

struct ScriptedConnection {
	using Conn = scg::tcp::detail::StreamConnection<ScriptedStream, ScriptedOps>;

	explicit ScriptedConnection(uint32_t maxRecv = 0)
		: conn(std::make_shared<Conn>(ScriptedStream(*io, script), 0, maxRecv, io, 0)) {}
	~ScriptedConnection() {
		// The operations still pending hold the connection, which holds the script.
		script->finishWrite = nullptr;
		script->feed = nullptr;
	}
	void run() {
		io->restart();
		io->poll();
	}
	std::shared_ptr<asio::io_context> io = std::make_shared<asio::io_context>();
	std::shared_ptr<ScriptedStream::Script> script = std::make_shared<ScriptedStream::Script>();
	std::shared_ptr<Conn> conn;
};

std::vector<uint8_t> frameOf(size_t size, uint8_t seed) {
	std::vector<uint8_t> payload(size);
	for (size_t i = 0; i < size; i++) {
		payload[i] = static_cast<uint8_t>(seed + i * 7 + i / 251);
	}
	return payload;
}

void appendFramed(std::vector<uint8_t>& out, const std::vector<uint8_t>& payload) {
	auto len = static_cast<uint32_t>(payload.size());
	for (int shift = 24; shift >= 0; shift -= 8) {
		out.push_back(static_cast<uint8_t>(len >> shift));
	}
	out.insert(out.end(), payload.begin(), payload.end());
}

} // namespace

// Frames sent while a write is under way go out together in the next, in order
// and unchanged, whatever their sizes.
void test_tcp_combines_queued_writes() {
	ScriptedConnection c;
	auto& writes = c.script->writes;

	std::vector<uint8_t> first;
	appendFramed(first, frameOf(10, 1));
	c.conn->sendOwned(frameOf(10, 1));
	c.run();
	TEST_CHECK(writes.size() == 1 && writes[0] == first);

	std::vector<uint8_t> second;
	for (int i = 0; i < 500; i++) {
		auto payload = frameOf(size_t(i % 90), static_cast<uint8_t>(i));
		appendFramed(second, payload);
		c.conn->sendOwned(std::move(payload));
	}
	c.run();
	TEST_CHECK(writes.size() == 1); // one at a time
	c.script->finishWrite();
	c.run();
	TEST_CHECK(writes.size() == 2 && writes[1] == second);
	TEST_MSG("%zu writes", writes.size());
	c.script->finishWrite();
	c.run();
	TEST_CHECK(writes.size() == 2);

	// Payloads on both sides of the copy limit, an empty one, and more large ones
	// than a single write takes.
	std::vector<uint8_t> expected;
	const size_t limit = ScriptedOps::coalesceLimit;
	std::vector<size_t> sizes = {0, 1, limit - 1, limit, limit + 1, 3, 0, 100000, 5, 300000, 7};
	sizes.insert(sizes.end(), 100, limit + 1);
	for (size_t size : sizes) {
		appendFramed(expected, frameOf(size, static_cast<uint8_t>(size)));
		c.conn->sendOwned(frameOf(size, static_cast<uint8_t>(size)));
	}
	c.run();
	size_t done = 2;
	std::vector<uint8_t> got;
	while (done < writes.size()) {
		got.insert(got.end(), writes[done].begin(), writes[done].end());
		done++;
		c.script->finishWrite();
		c.run();
	}
	TEST_CHECK(got == expected);
	TEST_CHECK(done - 2 <= 2 * (expected.size() / 65536 + 1)); // asio writes up to 64 KiB at a time
	TEST_MSG("%zu writes for %zu frames", done - 2, sizes.size());

	// An idle connection writes the next frame at once, and close() lets what is
	// queued go out first.
	c.conn->sendOwned(frameOf(4, 9));
	c.conn->sendOwned(frameOf(5, 9));
	c.conn->close();
	c.run();
	TEST_CHECK(writes.size() == done + 1 && writes.back().size() == 4 + 4 + 4 + 5);
	c.script->finishWrite();
	c.run();
	TEST_CHECK(c.conn->sendOwned(frameOf(1, 1)) != nullptr);
}

// Frames arrive intact and in order however the bytes are split between reads.
void test_tcp_reads_frames_from_any_split() {
	const size_t small = scg::tcp::detail::MIN_READ_BUFFER;
	const size_t large = scg::tcp::detail::MAX_READ_BUFFER;
	std::vector<size_t> sizes = {0, 1, 2, 100, 0, 0, small - 5, small - 4, small - 3, small, 50, 2 * small - 4, 2 * small,
		large - 5, large - 4, large - 3, 7, 5 * large, 1};
	sizes.insert(sizes.end(), 300, 20);
	std::vector<uint8_t> bytes;
	for (size_t i = 0; i < sizes.size(); i++) {
		appendFramed(bytes, frameOf(sizes[i], static_cast<uint8_t>(i)));
	}

	uint32_t rng = 12345;
	auto random = [&rng](uint32_t bound) {
		rng = rng * 1664525u + 1013904223u;
		return (rng >> 8) % bound;
	};
	const std::vector<std::pair<const char*, std::function<size_t()>>> splits = {
		{"as much as fits", []() { return size_t(1) << 30; }},
		{"up to 9 bytes", [&]() { return size_t(1 + random(9)); }},
		{"up to 10000 bytes", [&]() { return size_t(1 + random(10000)); }},
		{"4099 bytes", []() { return size_t(4099); }},
	};
	for (const auto& split : splits) {
		ScriptedConnection c;
		size_t received = 0;
		size_t wrong = 0;
		c.conn->setOwnedMessageHandler([&](std::vector<uint8_t>&& frame) {
			if (received >= sizes.size() || frame != frameOf(sizes[received], static_cast<uint8_t>(received))) {
				wrong++;
			}
			received++;
		});
		c.run();
		size_t pos = 0;
		size_t reads = 0;
		size_t stalled = 0;
		while (pos < bytes.size() && stalled < 2) {
			size_t n = (std::min)(split.second(), bytes.size() - pos);
			size_t taken = c.script->feed(std::vector<uint8_t>(bytes.begin() + pos, bytes.begin() + pos + n));
			stalled = taken == 0 ? stalled + 1 : 0;
			pos += taken;
			reads++;
			c.run();
		}
		TEST_CHECK(received == sizes.size() && wrong == 0);
		TEST_MSG("%s: %zu of %zu frames, %zu wrong", split.first, received, sizes.size(), wrong);
		if (split.first == splits[0].first) {
			TEST_CHECK(reads < 40); // many frames per read
			TEST_MSG("%zu reads", reads);
		}
		c.conn->closeNow();
	}

	// The limit applies to every frame, wherever it is in the buffer.
	ScriptedConnection c(100);
	std::vector<size_t> got;
	std::string failure;
	c.conn->setFailHandler([&](const scg::error::Error& err) { failure = err.message(); });
	c.conn->setOwnedMessageHandler([&](std::vector<uint8_t>&& frame) { got.push_back(frame.size()); });
	c.run();
	std::vector<uint8_t> limited;
	for (size_t size : {size_t(100), size_t(101), size_t(1)}) {
		appendFramed(limited, frameOf(size, 0));
	}
	c.script->feed(limited);
	c.run();
	TEST_CHECK((got == std::vector<size_t>{100}));
	TEST_CHECK(contains(failure, "exceeds receive limit"));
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
	TEST(test_schema_encoding),
	TEST(test_schema_mismatch_is_rejected),
	TEST(test_stream_handler_error_has_plain_status),
	TEST(test_client_sends_schema_until_accepted),
	TEST(test_stream_queue_bounds_bytes),
	TEST(test_stream_byte_limit_is_configurable),
	TEST(test_registration_while_serving),
	TEST(test_tcp_combines_queued_writes),
	TEST(test_tcp_reads_frames_from_any_split),
	{ NULL, NULL }
};
