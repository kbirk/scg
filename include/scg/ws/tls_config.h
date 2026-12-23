#pragma once

#include "scg/ws/config.h"
#include <websocketpp/transport/asio/endpoint.hpp>
#include <websocketpp/transport/asio/security/tls.hpp>

#include <utility>

namespace scg {
namespace ws {
namespace detail {

// TlsSocket reports the end of a TLS shutdown to websocketpp.
//
// A shutdown that has to wait for a read already under way (there always is one)
// succeeds, but asio 1.30 then reports operation_aborted, the result of the timer
// it waited on. websocketpp takes that to mean that its own timeout has fired and
// leaves the rest to it, so every graceful close kept the connection, and delayed
// its close handler, for 5 seconds.
class TlsSocket : public websocketpp::transport::asio::tls_socket::connection {
protected:
	void async_shutdown(websocketpp::transport::asio::socket::shutdown_handler callback)
	{
		connection::async_shutdown([callback = std::move(callback)](const asio::error_code& ec) {
			callback(ec == asio::error::operation_aborted ? asio::error_code() : ec);
		});
	}
};

class TlsSocketEndpoint : public websocketpp::transport::asio::tls_socket::endpoint {
public:
	typedef TlsSocket socket_con_type;
	typedef socket_con_type::ptr socket_con_ptr;
};

// TlsConfig is one of websocketpp's TLS configurations with TlsSocket.
template <typename Base>
struct TlsConfig : public Base {
	typedef TlsConfig type;
	typedef Base base;

	struct transport_config : public Base::transport_config {
		typedef TlsSocketEndpoint socket_type;
	};

	typedef websocketpp::transport::asio::endpoint<transport_config> transport_type;
};

} // namespace detail
} // namespace ws
} // namespace scg
