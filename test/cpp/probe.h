#pragma once

// Lets a client see, from another process, what the end of one of its calls looks
// like to the handler (the C++ side of ProbeMiddleware in test/go/chat/probe.go).
//
// A ping with "probe" metadata runs until its context reports that the call ended
// and records how that went under the given name; a ping with "probe-result"
// metadata returns what was recorded under that name as the pong's count.

#include <chrono>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#include "scg/middleware.h"
#include "pingpong/pingpong.h"

constexpr int32_t PROBE_PENDING = 0;  // unknown name, or still running
constexpr int32_t PROBE_ENDED = 1;    // the call ended; it had no deadline
constexpr int32_t PROBE_DEADLINE = 2; // the call ended; it had a deadline
constexpr int32_t PROBE_RAN_OUT = 3;  // the call had not ended after 5 s

inline std::pair<std::shared_ptr<scg::type::Message>, scg::error::Error> probeMiddleware(
	scg::context::Context& ctx, const scg::type::Message& req, scg::middleware::Handler next)
{
	static std::mutex mu;
	static std::map<std::string, int32_t> outcomes;

	auto response = std::make_shared<pingpong::PongResponse>();
	std::string name;
	if (!ctx.get(name, "probe")) {
		int32_t outcome = ctx.hasDeadline() ? PROBE_DEADLINE : PROBE_ENDED;
		auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		while (!ctx.isCancelled()) {
			if (std::chrono::steady_clock::now() > limit) {
				outcome = PROBE_RAN_OUT;
				break;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		{
			std::lock_guard<std::mutex> lock(mu);
			outcomes[name] = outcome;
		}
		// The reply could otherwise arrive before the caller's own timer fires.
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
		return {response, nullptr};
	}
	if (!ctx.get(name, "probe-result")) {
		std::lock_guard<std::mutex> lock(mu);
		response->pong.count = outcomes[name];
		return {response, nullptr};
	}
	return next(ctx, req);
}
