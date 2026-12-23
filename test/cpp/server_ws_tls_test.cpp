#include <cstdio>
#include <thread>
#include <chrono>
#include <atomic>
#include <csignal>

#include "scg/server.h"
#include "scg/ws/transport_server_tls.h"
#include "pingpong/pingpong.h"
#include "chat_impl.h"
#include "probe.h"

std::atomic<bool> running(true);

void signalHandler(int signum) {
	printf("Interrupt signal (%d) received.\n", signum);
	running = false;
}

class PingPongServerImpl : public pingpong::PingPongServer {
public:
	std::pair<pingpong::PongResponse, scg::error::Error> ping(const scg::context::Context& ctx, const pingpong::PingRequest& req) override {
	// Echo back the payload with incremented count
	pingpong::PongResponse response;
	response.pong.count = req.ping.count + 1;
	response.pong.payload = req.ping.payload;

	return std::make_pair(response, nullptr);
	}
};

int main() {
	// Set up signal handler for graceful shutdown
	signal(SIGINT, signalHandler);
	signal(SIGTERM, signalHandler);

	// Configure transport with TLS
	scg::ws::ServerTransportTLSConfig transportConfig;
	transportConfig.port = 8000;
	transportConfig.certFile = "../../server.crt";
	transportConfig.keyFile = "../../server.key";

	// Configure server
	scg::rpc::ServerConfig config;
	config.transport = std::make_shared<scg::ws::ServerTransportWSTLS>(transportConfig);
	config.errorHandler = [](const scg::error::Error& err) {
		printf("Server error: %s\n", err.message().c_str());
	};

	// Create server
	auto server = std::make_shared<scg::rpc::Server>(config);

	// Create and register service implementation
	server->addMiddleware(probeMiddleware);
	auto impl = std::make_shared<PingPongServerImpl>();
	pingpong::registerPingPongServer(server.get(), impl);
	pingpong::registerChatServer(server.get(), std::make_shared<ChatServerImpl>());

	// Start server in background thread
	auto err = server->start();
	if (err) {
		printf("Failed to start server: %s\n", err.message().c_str());
		return 1;
	}

	printf("WebSocket TLS server started on port %d\n", transportConfig.port);

	// Wait for shutdown signal
	while (running) {
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
	}

	// Stop server
	server->shutdown();

	return 0;
}
