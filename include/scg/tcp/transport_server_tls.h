#pragma once

#include "scg/tcp/connection.h"
#include "scg/tcp/transport_server.h"
#include "scg/tcp/transport_client_tls.h"

#include <asio/ssl.hpp>

#include <algorithm>
#include <chrono>
#include <memory>
#include <string>
#include <vector>

namespace scg {
namespace tcp {

struct ServerTransportTLSConfig {
	int port = 0;
	std::string certFile;
	std::string keyFile;
	uint32_t maxSendMessageSize = 0; // 0 for no limit
	uint32_t maxRecvMessageSize = scg::rpc::DEFAULT_MAX_RECV_MESSAGE_SIZE; // 0 disables the cap
	size_t maxWriteQueueBytes = DEFAULT_MAX_WRITE_QUEUE_BYTES; // 0 disables the cap
	size_t ioThreads = 0; // see ServerTransportConfig
	// handshakeTimeout closes accepted sockets that do not complete the TLS
	// handshake in time, so idle connections cannot pin file descriptors.
	std::chrono::milliseconds handshakeTimeout{10000};
};

class ServerTransportTCPTLS : public detail::ServerTransportBase<ConnectionTLS> {
public:
	ServerTransportTCPTLS(const ServerTransportTLSConfig& config)
		: ServerTransportBase("TCP TLS", config.port, config.ioThreads)
		, config_(config)
		, ssl_context_(asio::ssl::context::tls_server)
		, handshakes_(loops_.size())
	{
		ssl_context_.set_options(
			asio::ssl::context::default_workarounds
			| asio::ssl::context::no_sslv2
			| asio::ssl::context::no_sslv3
			| asio::ssl::context::no_tlsv1
			| asio::ssl::context::no_tlsv1_1
			| asio::ssl::context::single_dh_use);
#if OPENSSL_VERSION_NUMBER >= 0x10100000L
		SSL_CTX_set_min_proto_version(ssl_context_.native_handle(), TLS1_2_VERSION);
#endif

		ssl_context_.use_certificate_chain_file(config_.certFile);
		ssl_context_.use_private_key_file(config_.keyFile, asio::ssl::context::pem);
	}

	~ServerTransportTCPTLS() override
	{
		destroy();
	}

private:
	struct Handshake {
		Handshake(asio::ip::tcp::socket socket, asio::ssl::context& ctx, asio::io_context& io)
			: stream(std::move(socket), ctx)
			, timer(io)
		{
		}
		asio::ssl::stream<asio::ip::tcp::socket> stream;
		asio::steady_timer timer;
	};

	void serve(size_t i, asio::ip::tcp::socket socket) override
	{
		auto hs = std::make_shared<Handshake>(std::move(socket), ssl_context_, *loops_.io(i));
		trackHandshake(handshakes_[i], hs);

		hs->timer.expires_after(config_.handshakeTimeout);
		hs->timer.async_wait([hs](const std::error_code& ec) {
			if (ec) {
				return; // handshake finished (timer cancelled)
			}
			SCG_LOG_ERROR("TCP TLS handshake timed out");
			asio::error_code ignored;
			hs->stream.next_layer().close(ignored);
		});
		std::weak_ptr<ServerTransportBase> weak = shared_from_this();
		hs->stream.async_handshake(asio::ssl::stream_base::server, [weak, hs, i](const std::error_code& error) {
			hs->timer.cancel();
			auto self = std::static_pointer_cast<ServerTransportTCPTLS>(weak.lock());
			if (error || !self || self->stopping()) {
				return;
			}
			const auto& config = self->config_;
			self->onConnected(i, std::make_shared<ConnectionTLS>(std::move(hs->stream), config.maxSendMessageSize, config.maxRecvMessageSize, self->loops_.io(i), config.maxWriteQueueBytes));
		});
	}

	void closePending(size_t i) override
	{
		for (auto& weak : handshakes_[i]) {
			if (auto hs = weak.lock()) {
				asio::error_code ec;
				hs->timer.cancel();
				hs->stream.next_layer().close(ec);
			}
		}
		handshakes_[i].clear();
	}

	static void trackHandshake(std::vector<std::weak_ptr<Handshake>>& handshakes, const std::shared_ptr<Handshake>& hs)
	{
		if (handshakes.size() >= 64) {
			handshakes.erase(std::remove_if(handshakes.begin(), handshakes.end(), [](const std::weak_ptr<Handshake>& w) {
				return w.expired();
			}), handshakes.end());
		}
		handshakes.push_back(hs);
	}

	ServerTransportTLSConfig config_;
	asio::ssl::context ssl_context_;
	std::vector<std::vector<std::weak_ptr<Handshake>>> handshakes_; // by loop, on that loop's thread
};

} // namespace tcp
} // namespace scg
