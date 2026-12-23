#pragma once

// Test-only helpers for misbehaving peers (POSIX sockets or Winsock). Not part
// of the runtime.

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <chrono>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

namespace rawtest {

#ifdef _WIN32
using Socket = SOCKET;
constexpr Socket NO_SOCKET = INVALID_SOCKET;
constexpr int SEND_FLAGS = 0;
constexpr int SHUTDOWN_WRITE = SD_SEND;
inline void startSockets() {
	static const int started = [] {
		WSADATA data;
		return WSAStartup(MAKEWORD(2, 2), &data);
	}();
	(void)started;
}
inline void closeSocket(Socket s) { ::closesocket(s); }
#else
using Socket = int;
constexpr Socket NO_SOCKET = -1;
constexpr int SEND_FLAGS = MSG_NOSIGNAL;
constexpr int SHUTDOWN_WRITE = SHUT_WR;
inline void startSockets() {}
inline void closeSocket(Socket s) { ::close(s); }
#endif

// readable waits up to timeoutMs for data, EOF or an error.
inline bool readable(Socket s, int timeoutMs) {
	pollfd p{};
	p.fd = s;
	p.events = POLLIN;
#ifdef _WIN32
	return ::WSAPoll(&p, 1, timeoutMs) > 0;
#else
	return ::poll(&p, 1, timeoutMs) > 0;
#endif
}

// recvSome reads up to size bytes; 0 or less means EOF or an error.
inline int recvSome(Socket s, uint8_t* data, size_t size) {
#ifdef _WIN32
	return ::recv(s, reinterpret_cast<char*>(data), static_cast<int>(size), 0);
#else
	return static_cast<int>(::recv(s, data, size, 0));
#endif
}

// RawSocket is a plain blocking TCP client used to misbehave on purpose.
class RawSocket {
public:
	explicit RawSocket(int port) {
		startSockets();
		fd_ = socket(AF_INET, SOCK_STREAM, 0);
		sockaddr_in addr{};
		addr.sin_family = AF_INET;
		addr.sin_port = htons(static_cast<uint16_t>(port));
		inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
		for (int i = 0; i < 50; i++) {
			if (::connect(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
				connected_ = true;
				break;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
		}
	}
	~RawSocket() {
		if (fd_ != NO_SOCKET) {
			closeSocket(fd_);
		}
	}
	bool connected() const { return connected_; }
	Socket fd() const { return fd_; }
	void setRecvBuffer(int bytes) { setsockopt(fd_, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&bytes), sizeof(bytes)); }
	bool write(const std::vector<uint8_t>& data) {
		size_t off = 0;
		while (off < data.size()) {
			auto n = ::send(fd_, reinterpret_cast<const char*>(data.data()) + off, static_cast<int>(data.size() - off), SEND_FLAGS);
			if (n <= 0) {
				return false;
			}
			off += size_t(n);
		}
		return true;
	}
	void shutdownWrite() { ::shutdown(fd_, SHUTDOWN_WRITE); }
	// waitClosed reads (discarding) until the peer closes or timeoutMs passes.
	bool waitClosed(int timeoutMs) {
		auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
		uint8_t buf[4096];
		while (std::chrono::steady_clock::now() < deadline) {
			if (readable(fd_, 50) && recvSome(fd_, buf, sizeof(buf)) <= 0) {
				return true;
			}
		}
		return false;
	}
	// readFrame reads one length-prefixed frame's payload; empty on timeout or close.
	std::vector<uint8_t> readFrame(int timeoutMs) {
		std::vector<uint8_t> header(4);
		if (!readFull(header, timeoutMs)) {
			return {};
		}
		std::vector<uint8_t> payload((size_t(header[0]) << 24) | (size_t(header[1]) << 16) | (size_t(header[2]) << 8) | size_t(header[3]));
		return readFull(payload, timeoutMs) ? payload : std::vector<uint8_t>{};
	}

private:
	bool readFull(std::vector<uint8_t>& out, int timeoutMs) {
		auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
		size_t off = 0;
		while (off < out.size()) {
			if (std::chrono::steady_clock::now() >= deadline) {
				return false;
			}
			if (!readable(fd_, 50)) {
				continue;
			}
			int n = recvSome(fd_, out.data() + off, out.size() - off);
			if (n <= 0) {
				return false;
			}
			off += size_t(n);
		}
		return true;
	}

	Socket fd_ = NO_SOCKET;
	bool connected_ = false;
};

inline std::vector<uint8_t> framed(const std::vector<uint8_t>& payload) {
	uint32_t len = static_cast<uint32_t>(payload.size());
	std::vector<uint8_t> out(4 + payload.size());
	out[0] = uint8_t(len >> 24);
	out[1] = uint8_t(len >> 16);
	out[2] = uint8_t(len >> 8);
	out[3] = uint8_t(len);
	std::copy(payload.begin(), payload.end(), out.begin() + 4);
	return out;
}

// readHeaders reads until the end of an HTTP header block ("\r\n\r\n").
inline std::string readHttpHeaders(Socket fd, int timeoutMs)
{
	std::string out;
	auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
	uint8_t c = 0;
	while (std::chrono::steady_clock::now() < deadline) {
		if (!readable(fd, 50)) {
			continue;
		}
		if (recvSome(fd, &c, 1) != 1) {
			break;
		}
		out.push_back(static_cast<char>(c));
		if (out.size() >= 4 && out.compare(out.size() - 4, 4, "\r\n\r\n") == 0) {
			break;
		}
	}
	return out;
}

// wsClientFrame builds a masked binary WebSocket frame (zero mask key, so the
// payload bytes are sent unchanged).
inline std::vector<uint8_t> wsClientFrame(const std::vector<uint8_t>& payload)
{
	std::vector<uint8_t> out;
	out.push_back(0x82); // FIN + binary
	size_t n = payload.size();
	if (n < 126) {
		out.push_back(static_cast<uint8_t>(0x80 | n));
	} else if (n <= 0xFFFF) {
		out.push_back(0x80 | 126);
		out.push_back(static_cast<uint8_t>(n >> 8));
		out.push_back(static_cast<uint8_t>(n));
	} else {
		out.push_back(0x80 | 127);
		for (int i = 7; i >= 0; i--) {
			out.push_back(static_cast<uint8_t>(uint64_t(n) >> (8 * i)));
		}
	}
	for (int i = 0; i < 4; i++) {
		out.push_back(0); // mask key
	}
	out.insert(out.end(), payload.begin(), payload.end());
	return out;
}

} // namespace rawtest
