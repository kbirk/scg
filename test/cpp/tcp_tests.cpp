#include "test_suite.h"
#include "scg/tcp/transport_server.h"
#include "scg/tcp/transport_server_tls.h"
#include "scg/tcp/transport_client.h"
#include "scg/tcp/transport_client_tls.h"

#include <fstream>
#include <future>
#include <map>
#include <set>
#include <sstream>
#include "crash_handler.h"
#include "fake_transport.h"
#include "raw_socket.h"
#include "test_certs.h"

// ============================================================================
// TCP Transport Factory
// ============================================================================

TransportFactory createTCPTransportFactory() {
	TransportFactory factory;
	factory.name = "TCP";

	factory.createServerTransport = [](int id) -> std::shared_ptr<scg::rpc::ServerTransport> {
		scg::tcp::ServerTransportConfig transportConfig;
		transportConfig.port = 19000 + id;
		return std::make_shared<scg::tcp::ServerTransportTCP>(transportConfig);
	};

	factory.createClientTransport = [](int id) -> std::shared_ptr<scg::rpc::ClientTransport> {
		scg::tcp::ClientTransportConfig transportConfig;
		transportConfig.host = "127.0.0.1";
		transportConfig.port = 19000 + id;
		return std::make_shared<scg::tcp::ClientTransportTCP>(transportConfig);
	};

	factory.createLimitedClientTransport = [](int id) -> std::shared_ptr<scg::rpc::ClientTransport> {
		scg::tcp::ClientTransportConfig transportConfig;
		transportConfig.host = "127.0.0.1";
		transportConfig.port = 19000 + id;
		transportConfig.maxSendMessageSize = 1024;
		transportConfig.maxRecvMessageSize = 1024;
		return std::make_shared<scg::tcp::ClientTransportTCP>(transportConfig);
	};

	factory.createLimitedServerTransport = [](int id) -> std::shared_ptr<scg::rpc::ServerTransport> {
		scg::tcp::ServerTransportConfig transportConfig;
		transportConfig.port = 19000 + id;
		transportConfig.maxSendMessageSize = 1024;
		return std::make_shared<scg::tcp::ServerTransportTCP>(transportConfig);
	};

	return factory;
}

// ============================================================================
// TCP+TLS Transport Factory
// ============================================================================

TransportFactory createTCPTLSTransportFactory() {
	TransportFactory factory;
	factory.name = "TCP-TLS";

	factory.createServerTransport = [](int id) -> std::shared_ptr<scg::rpc::ServerTransport> {
		scg::tcp::ServerTransportTLSConfig transportConfig;
		transportConfig.port = 19100 + id;
		transportConfig.certFile = "../../server.crt";
		transportConfig.keyFile = "../../server.key";
		return std::make_shared<scg::tcp::ServerTransportTCPTLS>(transportConfig);
	};

	factory.createClientTransport = [](int id) -> std::shared_ptr<scg::rpc::ClientTransport> {
		scg::tcp::ClientTransportTLSConfig transportConfig;
		transportConfig.host = "127.0.0.1";
		transportConfig.port = 19100 + id;
		transportConfig.verifyPeer = false;  // Self-signed cert
		return std::make_shared<scg::tcp::ClientTransportTCPTLS>(transportConfig);
	};

	factory.createLimitedClientTransport = [](int id) -> std::shared_ptr<scg::rpc::ClientTransport> {
		scg::tcp::ClientTransportTLSConfig transportConfig;
		transportConfig.host = "127.0.0.1";
		transportConfig.port = 19100 + id;
		transportConfig.verifyPeer = false;  // Self-signed cert
		transportConfig.maxSendMessageSize = 1024;
		transportConfig.maxRecvMessageSize = 1024;
		return std::make_shared<scg::tcp::ClientTransportTCPTLS>(transportConfig);
	};

	factory.createLimitedServerTransport = [](int id) -> std::shared_ptr<scg::rpc::ServerTransport> {
		scg::tcp::ServerTransportTLSConfig transportConfig;
		transportConfig.port = 19100 + id;
		transportConfig.certFile = "../../server.crt";
		transportConfig.keyFile = "../../server.key";
		transportConfig.maxSendMessageSize = 1024;
		return std::make_shared<scg::tcp::ServerTransportTCPTLS>(transportConfig);
	};

	return factory;
}

// ============================================================================
// Test Suite Entry Points
//
// The adversarial/standalone tests (malformed frames, keepalive black-hole,
// server keepalive, no-leak) are transport-agnostic and live in the shared
// runTestSuite (test_suite.h), so they run identically here and over WebSocket.
// ============================================================================

void test_tcp_suite() {
	installCrashHandler();

	TestSuiteConfig config;
	config.factory = createTCPTransportFactory();
	config.startingId = 0;
	config.maxRetries = 10;
	runTestSuite(config);
}

void test_tcp_tls_suite() {
	installCrashHandler();

	TestSuiteConfig config;
	config.factory = createTCPTLSTransportFactory();
	config.startingId = 0;
	config.maxRetries = 10;
	runTestSuite(config);
}


// ============================================================================
// TCP-specific tests: raw-socket peers, TLS verification, connect deadlines,
// write-queue bounds. Ports 19400+ (outside the suites' ranges).
// ============================================================================

namespace {

using rawtest::RawSocket;
using rawtest::framed;

std::shared_ptr<scg::rpc::Server> startTcpPingServer(int port, std::function<void(scg::tcp::ServerTransportConfig&)> configure = nullptr) {
	scg::tcp::ServerTransportConfig tcfg;
	tcfg.port = port;
	if (configure) {
		configure(tcfg);
	}
	scg::rpc::ServerConfig cfg;
	cfg.transport = std::make_shared<scg::tcp::ServerTransportTCP>(tcfg);
	cfg.errorHandler = [](const scg::error::Error&) {};
	auto server = std::make_shared<scg::rpc::Server>(cfg);
	pingpong::registerPingPongServer(server.get(), std::make_shared<PingPongServerImpl>());
	pingpong::registerChatServer(server.get(), std::make_shared<ChatServerImpl>());
	TEST_CHECK(!server->start());
	return server;
}

bool pingOverTcp(int port) {
	scg::tcp::ClientTransportConfig tcfg;
	tcfg.host = "127.0.0.1";
	tcfg.port = port;
	scg::rpc::ClientConfig cfg;
	cfg.transport = std::make_shared<scg::tcp::ClientTransportTCP>(tcfg);
	auto client = std::make_shared<scg::rpc::Client>(cfg);
	if (!connectWithRetries(client, 20)) {
		return false;
	}
	pingpong::PingPongClient pp(client);
	auto c = deadlineIn(5000);
	pingpong::PingRequest req;
	return pp.ping(c, req).second == nullptr;
}

} // namespace

// A frame header larger than maxRecvMessageSize closes the connection before
// any allocation; a truncated frame followed by FIN closes it too. The server
// keeps serving.
void test_tcp_hostile_frames() {
	const int port = 19400;
	auto server = startTcpPingServer(port);

	{
		RawSocket raw(port);
		TEST_CHECK(raw.connected());
		raw.write({0xFF, 0xFF, 0xFF, 0xFF});
		TEST_CHECK(raw.waitClosed(3000));
	}
	{
		RawSocket raw(port);
		TEST_CHECK(raw.connected());
		raw.write({0x00, 0x00, 0x00, 100, 1, 2, 3, 4, 5}); // promises 100 bytes, sends 5
		raw.shutdownWrite();
		TEST_CHECK(raw.waitClosed(3000));
	}
	TEST_CHECK(pingOverTcp(port));
	server->shutdown();
}

// A TLS server closes accepted sockets that never complete the handshake.
void test_tcp_tls_handshake_timeout() {
	const int port = 19401;
	scg::tcp::ServerTransportTLSConfig tcfg;
	tcfg.port = port;
	tcfg.certFile = "../../server.crt";
	tcfg.keyFile = "../../server.key";
	tcfg.handshakeTimeout = std::chrono::milliseconds(300);
	scg::rpc::ServerConfig cfg;
	cfg.transport = std::make_shared<scg::tcp::ServerTransportTCPTLS>(tcfg);
	auto server = std::make_shared<scg::rpc::Server>(cfg);
	pingpong::registerPingPongServer(server.get(), std::make_shared<PingPongServerImpl>());
	TEST_CHECK(!server->start());

	RawSocket raw(port);
	TEST_CHECK(raw.connected());
	auto start = std::chrono::steady_clock::now();
	TEST_CHECK(raw.waitClosed(5000)); // never send a ClientHello
	double ms = elapsedMs(start);
	printf("idle TLS socket closed after %.0fms\n", ms);
	TEST_CHECK(ms < 3000);
	server->shutdown();
}

namespace {

std::shared_ptr<scg::rpc::Server> startTlsServer(int port, const std::string& cert, const std::string& key) {
	scg::tcp::ServerTransportTLSConfig tcfg;
	tcfg.port = port;
	tcfg.certFile = cert;
	tcfg.keyFile = key;
	scg::rpc::ServerConfig cfg;
	cfg.transport = std::make_shared<scg::tcp::ServerTransportTCPTLS>(tcfg);
	auto server = std::make_shared<scg::rpc::Server>(cfg);
	pingpong::registerPingPongServer(server.get(), std::make_shared<PingPongServerImpl>());
	TEST_CHECK(!server->start());
	std::this_thread::sleep_for(std::chrono::milliseconds(100));
	return server;
}

scg::error::Error tlsConnect(const scg::tcp::ClientTransportTLSConfig& cfg) {
	scg::tcp::ClientTransportTCPTLS transport(cfg);
	auto res = transport.connect();
	if (res.first) {
		res.first->close();
	}
	return res.second;
}

} // namespace

// TLS verification: a default-constructed config verifies the peer, and the
// certificate must match the host name.
void test_tcp_tls_verification() {
	// Generated at run time (CN/SAN localhost); no key is checked in.
	const auto& localhost = testcerts::localhostCert();

	// Self-signed server certificate: a default config must refuse it.
	{
		const int port = 19402;
		auto server = startTlsServer(port, "../../server.crt", "../../server.key");
		scg::tcp::ClientTransportTLSConfig cfg; // verifyPeer defaults to true
		cfg.host = "127.0.0.1";
		cfg.port = port;
		TEST_CHECK(cfg.verifyPeer);
		auto err = tlsConnect(cfg);
		TEST_CHECK(err != nullptr);
		printf("default config vs self-signed: %s\n", err.message().c_str());
		server->shutdown();
	}

	// localhost certificate, trusted via caFile.
	{
		const int port = 19403;
		auto server = startTlsServer(port, localhost.certFile, localhost.keyFile);

		scg::tcp::ClientTransportTLSConfig good;
		good.host = "localhost";
		good.port = port;
		good.caFile = localhost.certFile;
		auto err = tlsConnect(good);
		TEST_CHECK(err == nullptr);
		TEST_MSG("matching host failed: %s", err.message().c_str());

		scg::tcp::ClientTransportTLSConfig mismatch = good;
		mismatch.host = "127.0.0.1"; // not in the certificate
		err = tlsConnect(mismatch);
		TEST_CHECK(err != nullptr);
		printf("host mismatch: %s\n", err.message().c_str());

		server->shutdown();
	}
}

// Connecting is bounded by the call deadline and does not hold the client
// lock: other threads are not blocked behind a slow connect.
void test_tcp_connect_deadline() {
	scg::tcp::ClientTransportConfig tcfg;
	tcfg.host = "10.255.255.1"; // non-routable: the connect hangs or fails
	tcfg.port = 9;
	scg::rpc::ClientConfig cfg;
	cfg.transport = std::make_shared<scg::tcp::ClientTransportTCP>(tcfg);
	auto client = std::make_shared<scg::rpc::Client>(cfg);
	pingpong::PingPongClient pp(client);

	// acutest's checks are not thread-safe: record in the thread, check after join.
	scg::error::Error callErr;
	double callMs = 0;
	std::thread caller([&]() {
		auto c = deadlineIn(300);
		pingpong::PingRequest req;
		auto start = std::chrono::steady_clock::now();
		callErr = pp.ping(c, req).second;
		callMs = elapsedMs(start);
	});
	std::this_thread::sleep_for(std::chrono::milliseconds(50));
	auto start = std::chrono::steady_clock::now();
	client->disconnect(); // must not wait for the connect
	double disconnectMs = elapsedMs(start);
	caller.join();
	printf("call to unreachable host: err=\"%s\" after %.0fms\n", callErr.message().c_str(), callMs);
	TEST_CHECK(callErr != nullptr);
	TEST_CHECK(callMs < 2000);
	TEST_CHECK(disconnectMs < 200);
}

// A peer that stops reading cannot make the server buffer without bound: once
// the write queue passes maxWriteQueueBytes the connection is failed and the
// stream handler exits.
void test_tcp_write_queue_bound() {
	const int port = 19404;
	auto server = startTcpPingServer(port, [](scg::tcp::ServerTransportConfig& c) {
		c.maxWriteQueueBytes = 256 * 1024;
	});
	std::this_thread::sleep_for(std::chrono::milliseconds(100));
	int baseline = currentThreadCount();

	RawSocket raw(port);
	raw.setRecvBuffer(4096);
	TEST_CHECK(raw.connected());

	// OPEN a subscribe stream asking for a huge number of events, then never read.
	const uint64_t streamID = 1;
	{
		scg::serialize::Writer w(64);
		w.write(scg::rpc::STREAM_PREFIX);
		w.write(streamID);
		w.write(scg::rpc::STREAM_FRAME_OPEN);
		w.write(scg::context::Context());
		w.write(pingpong::chatID);
		w.write(pingpong::chat_SubscribeID);
		TEST_CHECK(raw.write(framed(w.bytes())));
	}
	{
		pingpong::SubscribeRequest req;
		req.count = 10000000;
		TEST_CHECK(raw.write(framed(scg::rpc::serializeStreamMessage(streamID, req))));
		TEST_CHECK(raw.write(framed(scg::rpc::serializeStreamHalfClose(streamID))));
	}

	int final = 0;
	for (int i = 0; i < 100; i++) {
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
		final = currentThreadCount();
		if (final <= baseline) {
			break;
		}
	}
	printf("threads: baseline=%d final=%d\n", baseline, final);
	TEST_CHECK(final <= baseline); // the handler thread exited
	TEST_CHECK(raw.waitClosed(500)); // at once: what the system still had to send is dropped
	TEST_CHECK(pingOverTcp(port));
	server->shutdown();
}


// connectTimeout = 0 means "no timeout" (it used to make every connect fail
// instantly) and milliseconds::max() must not overflow the deadline.
void test_tcp_connect_timeout_zero_and_max() {
	const int port = 19405;
	auto server = startTcpPingServer(port);
	std::this_thread::sleep_for(std::chrono::milliseconds(100));

	for (auto timeout : {std::chrono::milliseconds(0), std::chrono::milliseconds::max()}) {
		scg::tcp::ClientTransportConfig tcfg;
		tcfg.host = "127.0.0.1";
		tcfg.port = port;
		tcfg.connectTimeout = timeout;
		scg::tcp::ClientTransportTCP transport(tcfg);
		auto res = transport.connect();
		TEST_CHECK(res.second == nullptr);
		TEST_MSG("connectTimeout=%lld: %s", (long long)timeout.count(), res.second.message().c_str());
		if (res.first) {
			res.first->close();
		}

		// Through the Client too (its own connectTimeout).
		scg::rpc::ClientConfig cfg;
		cfg.transport = std::make_shared<scg::tcp::ClientTransportTCP>(tcfg);
		cfg.connectTimeout = timeout;
		auto client = std::make_shared<scg::rpc::Client>(cfg);
		TEST_CHECK(client->connect() == nullptr);
		pingpong::PingPongClient pp(client);
		scg::context::Context c;
		c.setDeadline(std::chrono::system_clock::time_point::max()); // must not overflow
		pingpong::PingRequest req;
		TEST_CHECK(pp.ping(c, req).second == nullptr);
	}
	server->shutdown();
}

// A transport stopped before its loop starts must not run the loop
// (start() immediately followed by shutdown() raced stop() against run()).
void test_tcp_loop_state_contract() {
	asio::io_context io;
	scg::tcp::detail::ServerLoopState state;
	TEST_CHECK(state.beginRun(io));
	state.endRun();
	TEST_CHECK(!state.markStopping()); // not running any more
	TEST_CHECK(!state.beginRun(io));   // stopped before the loop starts
	state.clearStopping();
	TEST_CHECK(state.beginRun(io));
	TEST_CHECK(state.markStopping()); // running: caller must post its close
	state.endRun();

	// start() + immediate shutdown(), repeatedly, must neither hang nor crash.
	for (int i = 0; i < 30; i++) {
		auto server = startTcpPingServer(19406);
		server->shutdown();
	}
}

namespace {

// checkIoThreads runs a server transport without a server: it answers each message
// with the thread it arrived on, so the test can see how connections are spread.
void checkIoThreads(int port, size_t ioThreads, size_t expectedThreads,
	std::function<std::shared_ptr<scg::rpc::ServerTransport>(size_t)> newServer,
	std::function<std::shared_ptr<scg::rpc::ClientTransport>()> newClient) {
	struct Peer {
		std::shared_ptr<scg::rpc::Connection> conn;
		std::mutex mu;
		std::vector<std::string> replies;
		std::atomic<bool> closed{false};
	};
	std::mutex mu;
	std::vector<std::shared_ptr<scg::rpc::Connection>> accepted;
	std::atomic<int> ended{0};
	auto server = newServer(ioThreads);
	server->setOnConnection([&](std::shared_ptr<scg::rpc::Connection> conn) {
		std::weak_ptr<scg::rpc::Connection> weak = conn;
		conn->setFailHandler([&](const scg::error::Error&) { ended++; });
		conn->setCloseHandler([&]() { ended++; });
		conn->setMessageHandler([weak](const std::vector<uint8_t>&) {
			std::ostringstream id;
			id << std::this_thread::get_id();
			auto text = id.str();
			if (auto c = weak.lock()) {
				(void)c->send(std::vector<uint8_t>(text.begin(), text.end()));
			}
		});
		std::lock_guard<std::mutex> lock(mu);
		accepted.push_back(conn);
	});

	const size_t perThread = 3;
	const int messages = 50;
	// Twice, as a stopped transport can be started again.
	for (int round = 0; round < 2; round++) {
		ended = 0;
		TEST_ASSERT(!server->startListening());
		std::thread loop([&]() { server->runEventLoop(); });

		std::vector<std::shared_ptr<scg::rpc::ClientTransport>> transports;
		std::vector<std::unique_ptr<Peer>> peers;
		for (size_t i = 0; i < perThread * expectedThreads; i++) {
			auto transport = newClient();
			auto [conn, err] = transport->connect();
			TEST_ASSERT(!err);
			auto peer = std::make_unique<Peer>();
			auto p = peer.get();
			p->conn = conn;
			conn->setFailHandler([p](const scg::error::Error&) { p->closed = true; });
			conn->setCloseHandler([p]() { p->closed = true; });
			conn->setMessageHandler([p](const std::vector<uint8_t>& reply) {
				std::lock_guard<std::mutex> lock(p->mu);
				p->replies.emplace_back(reply.begin(), reply.end());
			});
			transports.push_back(transport);
			peers.push_back(std::move(peer));
		}
		for (int m = 0; m < messages; m++) {
			for (auto& p : peers) {
				TEST_CHECK(!p->conn->send({1, 2, 3}));
			}
		}
		std::map<std::string, size_t> connsOn;
		for (auto& p : peers) {
			TEST_CHECK(waitFor([&]() { std::lock_guard<std::mutex> lock(p->mu); return p->replies.size() == size_t(messages); }, 5000));
			std::lock_guard<std::mutex> lock(p->mu);
			std::set<std::string> threads(p->replies.begin(), p->replies.end());
			TEST_CHECK(threads.size() == 1); // a connection stays on its thread
			connsOn[*threads.begin()]++;
		}
		TEST_CHECK(connsOn.size() == expectedThreads);
		TEST_MSG("port %d: %zu threads used, expected %zu", port, connsOn.size(), expectedThreads);
		for (const auto& entry : connsOn) {
			TEST_CHECK(entry.second == perThread);
		}

		// Stopping closes the connections of every thread and reports each of them.
		server->stop();
		loop.join();
		TEST_CHECK(ended == int(peers.size()));
		TEST_MSG("%d of %zu connections reported their end", ended.load(), peers.size());
		for (auto& p : peers) {
			TEST_CHECK(waitFor([&]() { return p->closed.load(); }, 3000));
		}
		for (auto& t : transports) {
			t->shutdown();
		}
		std::lock_guard<std::mutex> lock(mu);
		for (auto& weak : accepted) {
			TEST_CHECK(weak.use_count() == 1); // nothing left queued holds it
		}
		accepted.clear();
	}

	// Stopping while clients are connecting neither hangs nor leaks a connection.
	for (int round = 0; round < 15; round++) {
		TEST_ASSERT(!server->startListening());
		std::thread loop([&]() { server->runEventLoop(); });
		std::vector<std::thread> clients;
		for (int i = 0; i < 4; i++) {
			clients.emplace_back([&]() {
				for (int n = 0; n < 3; n++) {
					auto transport = newClient();
					auto [conn, err] = transport->connect();
					if (!err) {
						(void)conn->send({1});
					}
					transport->shutdown();
				}
			});
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(round % 5));
		server->stop();
		loop.join();
		for (auto& c : clients) {
			c.join();
		}
		std::lock_guard<std::mutex> lock(mu);
		for (auto& conn : accepted) {
			TEST_CHECK(conn.use_count() == 1);
		}
		accepted.clear();
	}
}

} // namespace

// Connections are spread evenly over the configured number of I/O threads, and
// starting and stopping covers all of them.
void test_tcp_io_threads() {
	TEST_CHECK(scg::tcp::detail::ioThreadCount(0) >= 1 && scg::tcp::detail::ioThreadCount(0) <= 4);
	TEST_CHECK(scg::tcp::detail::ioThreadCount(7) == 7);
	for (size_t ioThreads : {size_t(1), size_t(3)}) {
		checkIoThreads(19413, ioThreads, ioThreads,
			[](size_t n) {
				scg::tcp::ServerTransportConfig c;
				c.port = 19413;
				c.ioThreads = n;
				return std::make_shared<scg::tcp::ServerTransportTCP>(c);
			},
			[]() {
				scg::tcp::ClientTransportConfig c;
				c.host = "127.0.0.1";
				c.port = 19413;
				return std::make_shared<scg::tcp::ClientTransportTCP>(c);
			});
	}
	checkIoThreads(19414, 3, 3,
		[](size_t n) {
			scg::tcp::ServerTransportTLSConfig c;
			c.port = 19414;
			c.certFile = "../../server.crt";
			c.keyFile = "../../server.key";
			c.ioThreads = n;
			return std::make_shared<scg::tcp::ServerTransportTCPTLS>(c);
		},
		[]() {
			scg::tcp::ClientTransportTLSConfig c;
			c.host = "127.0.0.1";
			c.port = 19414;
			c.verifyPeer = false;
			c.connectTimeout = std::chrono::milliseconds(2000);
			return std::make_shared<scg::tcp::ClientTransportTCPTLS>(c);
		});
}

namespace {

std::shared_ptr<scg::rpc::Server> startTcpChatServer(int port, std::shared_ptr<pingpong::ChatServer> chat, size_t maxConcurrentStreams = 0) {
	scg::tcp::ServerTransportConfig tcfg;
	tcfg.port = port;
	scg::rpc::ServerConfig cfg;
	cfg.transport = std::make_shared<scg::tcp::ServerTransportTCP>(tcfg);
	cfg.errorHandler = [](const scg::error::Error&) {};
	cfg.maxConcurrentStreams = maxConcurrentStreams;
	auto server = std::make_shared<scg::rpc::Server>(cfg);
	pingpong::registerChatServer(server.get(), chat);
	TEST_CHECK(!server->start());
	return server;
}

std::vector<uint8_t> openConnectFrame(uint64_t streamID) {
	return framed(scg::rpc::serializeStreamOpen(scg::context::Context(), streamID, pingpong::chatServerID, pingpong::chatServer_ConnectID));
}

std::vector<uint8_t> cancelFrame(uint64_t streamID) {
	return framed(scg::rpc::serializeStreamClose(streamID, scg::rpc::STREAM_STATUS_ERROR, "cancelled"));
}

// currentRssKiB reads the process's resident memory (-1 if unavailable).
long currentRssKiB() {
	std::ifstream f("/proc/self/status");
	std::string line;
	while (std::getline(f, line)) {
		if (line.rfind("VmRSS:", 0) == 0) {
			return std::strtol(line.c_str() + 6, nullptr, 10);
		}
	}
	return -1;
}

} // namespace

// A length header, or one followed by only the start of its body, must not make
// the server use the memory it declares. Bodies around each step of the
// incremental read arrive intact.
void test_tcp_body_allocation() {
	const int port = 19411;
	auto server = startTcpPingServer(port);

	long before = currentRssKiB();
	if (before >= 0) {
		std::vector<std::unique_ptr<RawSocket>> peers;
		for (int i = 0; i < 20; i++) {
			peers.push_back(std::make_unique<RawSocket>(port));
			TEST_CHECK(peers.back()->write({0x02, 0x00, 0x00, 0x00})); // declares 32 MiB
			if (i % 4 == 0) {
				// Most send nothing more; these stall after the first read step.
				TEST_CHECK(peers.back()->write(std::vector<uint8_t>(scg::tcp::detail::INITIAL_BODY_ALLOC)));
			}
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(500));
		long grownMiB = (currentRssKiB() - before) / 1024;
		TEST_CHECK(grownMiB < 100); // 640 MiB if allocated up front
		TEST_MSG("resident memory grew by %ld MiB", grownMiB);
	}
	{
		// The peer stops exactly where the first read step ends.
		RawSocket raw(port);
		std::vector<uint8_t> partial = {0x00, 0x10, 0x00, 0x00}; // declares 1 MiB
		partial.resize(4 + scg::tcp::detail::INITIAL_BODY_ALLOC);
		TEST_CHECK(raw.write(partial));
		raw.shutdownWrite();
		TEST_CHECK(raw.waitClosed(3000));
	}

	scg::tcp::ClientTransportConfig tcfg;
	tcfg.host = "127.0.0.1";
	tcfg.port = port;
	scg::rpc::ClientConfig cfg;
	cfg.transport = std::make_shared<scg::tcp::ClientTransportTCP>(tcfg);
	auto client = std::make_shared<scg::rpc::Client>(cfg);
	TEST_CHECK(connectWithRetries(client, 20));
	pingpong::PingPongClient pp(client);
	auto echoes = [&pp](size_t size) {
		pingpong::PingRequest req;
		req.ping.payload.valString.resize(size);
		for (size_t i = 0; i < size; i++) {
			req.ping.payload.valString[i] = char('a' + (i * 7 + i / 251) % 26);
		}
		auto c = deadlineIn(5000);
		auto res = pp.ping(c, req);
		return res.second == nullptr && res.first.pong.payload.valString == req.ping.payload.valString;
	};
	// The frame is somewhat larger than the string, so sweep the sizes just
	// below each step to land frames on both sides of it.
	const size_t step1 = scg::tcp::detail::INITIAL_BODY_ALLOC;
	const size_t step2 = step1 * scg::tcp::detail::BODY_GROWTH;
	int failures = 0;
	for (size_t step : {step1, step2}) {
		for (size_t size = step - 300; size <= step + 1; size++) {
			failures += echoes(size) ? 0 : 1;
		}
	}
	failures += echoes(3u << 20) ? 0 : 1;
	TEST_CHECK(failures == 0);
	TEST_MSG("%d payloads were not echoed intact", failures);

	client->disconnect();
	server->shutdown();
}

// A handle kept after its handler returned is dead: recv() delivers what was
// already buffered and then reports the close instead of blocking forever, and
// send() fails instead of sending frames after the terminal CLOSE.
void test_tcp_stream_handle_after_return() {
	const int port = 19408;
	struct State {
		std::mutex mu;
		HookedChat::Stream kept;
		std::vector<std::string> received;
		std::string closeError;
		std::atomic<bool> receiverDone{false};
	};
	auto state = std::make_shared<State>();
	auto chat = std::make_shared<HookedChat>([state](int, HookedChat::Stream stream) -> scg::error::Error {
		{
			std::lock_guard<std::mutex> lock(state->mu);
			state->kept = stream;
		}
		// Left running, and parked in recv(), when the handler returns.
		std::thread([state, stream]() {
			for (;;) {
				auto r = stream->recv();
				std::lock_guard<std::mutex> lock(state->mu);
				if (r.state == scg::rpc::StreamRecvState::Closed) {
					state->closeError = r.error ? r.error.message() : "";
					state->receiverDone = true;
					return;
				}
				state->received.push_back(r.message.text);
			}
		}).detach();
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
		return nullptr;
	});
	auto server = startTcpChatServer(port, chat);

	RawSocket raw(port);
	TEST_CHECK(raw.write(openConnectFrame(1)));
	pingpong::ChatMessage msg;
	msg.text = "hello";
	TEST_CHECK(raw.write(framed(scg::rpc::serializeStreamMessage(1, msg))));

	TEST_CHECK(waitFor([&]() { return state->receiverDone.load(); }, 3000));
	{
		std::lock_guard<std::mutex> lock(state->mu);
		TEST_CHECK(state->received == std::vector<std::string>{"hello"});
		TEST_CHECK(state->closeError == "stream closed");
		TEST_MSG("close error: \"%s\"", state->closeError.c_str());
		TEST_CHECK(state->kept && state->kept->send(msg) != nullptr);
	}
	TEST_CHECK(shutdownWithin(server, 5000));
}

// A client may reuse the id of a stream it cancelled. When the cancelled
// stream's handler returns it must not deregister the new stream, whose handler
// would then never learn that the connection dropped, hanging shutdown().
void test_tcp_stream_id_reuse() {
	const int port = 19409;
	auto release = std::make_shared<std::promise<void>>();
	std::shared_future<void> released = release->get_future().share();
	auto chat = std::make_shared<HookedChat>([released](int n, HookedChat::Stream stream) -> scg::error::Error {
		if (n == 1) {
			released.wait(); // slow to notice the cancellation
			return nullptr;
		}
		return stream->recv().error;
	});
	auto server = startTcpChatServer(port, chat);

	auto raw = std::make_unique<RawSocket>(port);
	TEST_CHECK(raw->write(openConnectFrame(1)));
	TEST_CHECK(waitFor([&]() { return chat->started == 1; }, 3000));
	TEST_CHECK(raw->write(cancelFrame(1)));
	TEST_CHECK(raw->write(openConnectFrame(1)));
	TEST_CHECK(waitFor([&]() { return chat->started == 2; }, 3000));

	release->set_value();
	TEST_CHECK(waitFor([&]() { return chat->running == 1; }, 3000));
	std::this_thread::sleep_for(std::chrono::milliseconds(100)); // let its cleanup finish

	raw.reset(); // disconnect
	TEST_CHECK(waitFor([&]() { return chat->running == 0; }, 3000));
	TEST_CHECK(shutdownWithin(server, 5000));
}

// Cancelling a stream does not free its maxConcurrentStreams slot until the
// handler returns, so a client that opens and cancels in a loop cannot make the
// server run more handler threads than the cap allows.
void test_tcp_stream_cap_counts_handlers() {
	const int port = 19410;
	const int limit = 2;
	auto release = std::make_shared<std::promise<void>>();
	std::shared_future<void> released = release->get_future().share();
	auto chat = std::make_shared<HookedChat>([released](int, HookedChat::Stream) -> scg::error::Error {
		released.wait();
		return nullptr;
	});
	auto server = startTcpChatServer(port, chat, limit);

	RawSocket raw(port);
	uint64_t streamID = 0;
	for (int i = 0; i < 100; i++) {
		streamID++;
		TEST_CHECK(raw.write(openConnectFrame(streamID)));
		TEST_CHECK(raw.write(cancelFrame(streamID)));
	}
	TEST_CHECK(waitFor([&]() { return chat->started >= limit; }, 3000));
	std::this_thread::sleep_for(std::chrono::milliseconds(200));
	TEST_CHECK(chat->started == limit);
	TEST_MSG("%d handlers ran with a cap of %d", chat->started.load(), limit);

	// Once the handlers return the slots are free again.
	release->set_value();
	TEST_CHECK(waitFor([&]() {
		raw.write(openConnectFrame(++streamID));
		return chat->started > limit;
	}, 3000));
	TEST_CHECK(shutdownWithin(server, 5000));
}

// However a handler ends, its maxConcurrentStreams slot is free by the time the
// client can see the stream close, so a client at the cap can open its next
// stream at once. This one does so while the CLOSE is still being sent.
void test_stream_reopen_at_cap() {
	const int streams = 6; // two for each way of ending
	auto chat = std::make_shared<HookedChat>([](int n, HookedChat::Stream) -> scg::error::Error {
		if (n % 3 == 1) {
			return scg::error::Error("failed");
		}
		if (n % 3 == 2) {
			throw std::runtime_error("threw");
		}
		return nullptr;
	});
	auto transport = std::make_shared<FakeServerTransport>();
	scg::rpc::ServerConfig cfg;
	cfg.transport = transport;
	cfg.errorHandler = [](const scg::error::Error&) {};
	cfg.maxConcurrentStreams = 1;
	auto server = std::make_shared<scg::rpc::Server>(cfg);
	pingpong::registerChatServer(server.get(), chat);
	TEST_CHECK(!server->start());

	auto conn = std::make_shared<FakeConnection>();
	std::atomic<uint64_t> streamID{0};
	auto openNext = [&]() {
		uint64_t id = ++streamID;
		if (id <= streams) {
			conn->deliver(scg::rpc::serializeStreamOpen(scg::context::Context(), id, pingpong::chatServerID, pingpong::chatServer_ConnectID));
		}
	};
	conn->onSend = openNext; // the handlers send nothing, so this is a CLOSE
	transport->accept(conn);
	openNext();

	TEST_CHECK(waitFor([&]() { return conn->sent().size() == streams; }, 3000));
	TEST_CHECK(chat->started == streams);
	TEST_MSG("%d of %d streams were served", chat->started.load(), streams);
	TEST_CHECK(shutdownWithin(server, 5000));
}

// The server's own rejections carry an error code after the message, so a client
// can tell them from an error returned by a handler, which carries none.
void test_tcp_error_codes() {
	const int port = 19412;
	scg::tcp::ServerTransportConfig tcfg;
	tcfg.port = port;
	scg::rpc::ServerConfig cfg;
	cfg.transport = std::make_shared<scg::tcp::ServerTransportTCP>(tcfg);
	cfg.errorHandler = [](const scg::error::Error&) {};
	cfg.maxPendingRequests = 1;
	auto server = std::make_shared<scg::rpc::Server>(cfg);
	pingpong::registerPingPongServer(server.get(), std::make_shared<CountingPingPong>());
	TEST_CHECK(!server->start());

	RawSocket raw(port);
	// The first request occupies the only slot, so the second is rejected at once.
	TEST_CHECK(raw.write(framed(pingRequest(1, "sleep", "300"))));
	TEST_CHECK(raw.write(framed(pingRequest(2, "sleep", "300"))));
	auto busy = parseReply(raw.readFrame(3000));
	TEST_CHECK(busy.requestID == 2);
	TEST_CHECK(busy.type == scg::rpc::ERROR_RESPONSE);
	TEST_CHECK(busy.message == "server overloaded");
	TEST_CHECK(busy.code == scg::rpc::ERROR_CODE_SERVER_BUSY);
	TEST_MSG("code = %d", busy.code);
	auto served = parseReply(raw.readFrame(3000));
	TEST_CHECK(served.requestID == 1);
	TEST_CHECK(served.type == scg::rpc::MESSAGE_RESPONSE);

	std::this_thread::sleep_for(std::chrono::milliseconds(50)); // let the slot free up
	TEST_CHECK(raw.write(framed(pingRequest(3, "throw", "1"))));
	auto failed = parseReply(raw.readFrame(3000));
	TEST_CHECK(failed.requestID == 3);
	TEST_CHECK(failed.type == scg::rpc::ERROR_RESPONSE);
	TEST_CHECK(contains(failed.message, "ping exploded"));
	TEST_CHECK(failed.code == 0);
	server->shutdown();
}

// A request still queued when the server shuts down is answered, with the code
// that says its handler never ran.
void test_shutdown_answers_queued_requests() {
	// The first two handlers wait to be released.
	struct Blocking : pingpong::PingPongServer {
		std::promise<void> release[2];
		std::atomic<int> started{0};
		std::pair<pingpong::PongResponse, scg::error::Error> ping(const scg::context::Context&, const pingpong::PingRequest&) override {
			int n = started++;
			if (n < 2) {
				release[n].get_future().wait();
			}
			return std::make_pair(pingpong::PongResponse(), nullptr);
		}
	};
	auto impl = std::make_shared<Blocking>();
	auto transport = std::make_shared<FakeServerTransport>();
	scg::rpc::ServerConfig cfg;
	cfg.transport = transport;
	cfg.errorHandler = [](const scg::error::Error&) {};
	cfg.workerThreads = 2;
	auto server = std::make_shared<scg::rpc::Server>(cfg);
	pingpong::registerPingPongServer(server.get(), impl);
	TEST_CHECK(!server->start());
	auto conn = std::make_shared<FakeConnection>();
	transport->accept(conn);

	// Two requests occupy both workers and a third is queued.
	conn->deliver(pingRequest(1, "k", "v"));
	conn->deliver(pingRequest(2, "k", "v"));
	TEST_CHECK(waitFor([&]() { return impl->started == 2; }, 3000));
	conn->deliver(pingRequest(3, "k", "v"));

	auto done = std::make_shared<std::atomic<bool>>(false);
	std::thread([server, done]() {
		server->shutdown();
		*done = true;
	}).detach();
	TEST_CHECK(waitFor([&]() { return !server->isRunning(); }, 3000));

	// One worker moves on to the queued request while shutdown() still waits for
	// the other.
	impl->release[0].set_value();
	TEST_CHECK(waitFor([&]() { return conn->sent().size() == 2; }, 3000));
	bool answered = false;
	for (const auto& frame : conn->sent()) {
		auto reply = parseReply(frame);
		if (reply.requestID == 3) {
			answered = true;
			TEST_CHECK(reply.type == scg::rpc::ERROR_RESPONSE);
			TEST_CHECK(reply.message == "server shutting down");
			TEST_CHECK(reply.code == scg::rpc::ERROR_CODE_SERVER_SHUTTING_DOWN);
			TEST_MSG("code = %d", reply.code);
		}
	}
	TEST_CHECK(answered);
	TEST_CHECK(!*done);
	impl->release[1].set_value();
	TEST_CHECK(waitFor([&]() { return done->load(); }, 5000));
	TEST_CHECK(impl->started == 2);
}

// helper method to reduce redundant test typing
#define TEST(x) {#x, x}

TEST_LIST = {
	TEST(test_tcp_suite),
	TEST(test_tcp_tls_suite),
	TEST(test_tcp_hostile_frames),
	TEST(test_tcp_tls_handshake_timeout),
	TEST(test_tcp_tls_verification),
	TEST(test_tcp_connect_deadline),
	TEST(test_tcp_write_queue_bound),
	TEST(test_tcp_connect_timeout_zero_and_max),
	TEST(test_tcp_loop_state_contract),
	TEST(test_tcp_io_threads),
	TEST(test_tcp_body_allocation),
	TEST(test_tcp_stream_handle_after_return),
	TEST(test_tcp_stream_id_reuse),
	TEST(test_tcp_stream_cap_counts_handlers),
	TEST(test_stream_reopen_at_cap),
	TEST(test_tcp_error_codes),
	TEST(test_shutdown_answers_queued_requests),
	{ NULL, NULL }
};
