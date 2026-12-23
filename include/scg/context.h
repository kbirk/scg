#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "scg/serialize.h"
#include "scg/error.h"
#include "scg/writer.h"
#include "scg/reader.h"

namespace scg {
namespace context {

// Reserved metadata keys carry what the runtimes tell each other about a call.
// They never appear in the metadata a service sees; a peer that predates them
// treats them as ordinary metadata. Both values are 8 little-endian bytes.
//
// TIMEOUT_KEY is the time left until the call's deadline, in microseconds. A
// duration is sent rather than a time so the peers' clocks need not agree.
constexpr const char* TIMEOUT_KEY = "scg-timeout";
// SCHEMA_KEY is the fingerprint of the method's messages; see rpc::checkSchema.
constexpr const char* SCHEMA_KEY = "scg-schema";

class Context {
public:

	Context()
		: hasDeadline_(false)
	{
	}

	static Context background()
	{
		return Context();
	}

	void setDeadline(std::chrono::system_clock::time_point deadline) {
		deadline_ = deadline;
		hasDeadline_ = true;
	}

	bool hasDeadline() const {
		return hasDeadline_;
	}

	std::chrono::system_clock::time_point getDeadline() const {
		return deadline_;
	}

	// isCancelled reports whether the caller has stopped waiting: in a server's
	// handler, because the client cancelled the call, disconnected or ended the
	// stream; in any context, because its deadline has passed. A handler doing
	// lengthy work can poll it to stop early.
	bool isCancelled() const {
		return (cancelFlag_ && cancelFlag_->load(std::memory_order_relaxed)) ||
			(hasDeadline_ && std::chrono::system_clock::now() >= deadline_);
	}

	// setCancelFlag is used by the server: isCancelled() reports the flag, which
	// copies of the context share.
	void setCancelFlag(std::shared_ptr<const std::atomic<bool>> flag) {
		cancelFlag_ = std::move(flag);
	}

	// forSending returns a copy whose metadata includes what the server is to be
	// told about a call: the time left until the deadline, if sendDeadline is set
	// and there is one, and the fingerprint of the method's messages (0 = none).
	Context forSending(bool sendDeadline, uint64_t schema) const {
		Context out(*this);
		out.values_.erase(TIMEOUT_KEY);
		out.values_.erase(SCHEMA_KEY);
		if (sendDeadline && hasDeadline_) {
			auto left = std::chrono::duration_cast<std::chrono::microseconds>(deadline_ - std::chrono::system_clock::now()).count();
			// Rounded up: the server's deadline must not be earlier than ours.
			out.putReserved(TIMEOUT_KEY, left > 0 ? static_cast<uint64_t>(left) + 1 : 1);
		}
		if (schema != 0) {
			out.putReserved(SCHEMA_KEY, schema);
		}
		return out;
	}

	// schema returns the fingerprint received with a call (0 = none).
	uint64_t schema() const {
		return schema_;
	}

	void clearSchema() {
		schema_ = 0;
	}

	inline void put(const std::string& key, const std::vector<uint8_t>& val)
	{
		values_[key] = val;
	}

	inline void put(const std::string& key, const char* val)
	{
		using scg::serialize::serialize;
		using scg::serialize::bit_size;

		std::string str(val);

		auto size = bit_size(str);

		std::vector<uint8_t> data;
		data.resize(scg::serialize::bits_to_bytes(size), 0);
		scg::serialize::WriterView writer(data);
		serialize(writer, str);

		values_[key] = std::move(data);
	}

	template <typename T>
	inline void put(const std::string& key, const T& val)
	{
		using scg::serialize::serialize;
		using scg::serialize::bit_size;

		auto size = bit_size(val);

		std::vector<uint8_t> data;
		data.resize(scg::serialize::bits_to_bytes(size), 0);
		scg::serialize::WriterView writer(data);
		serialize(writer, val);

		values_[key] = std::move(data);
	}

	inline scg::error::Error get(std::string& t, const std::string& key) const
	{
		using scg::serialize::deserialize;

		auto it = values_.find(key);
		if (it == values_.end()) {
			return scg::error::Error("Key `" + key + "` not found");
		}
		const auto& bs = it->second;
		scg::serialize::ReaderView reader(bs);
		return deserialize(t, reader);
	}

	template <typename T>
	inline scg::error::Error get(T& t, const std::string& key) const
	{
		using scg::serialize::deserialize;

		auto it = values_.find(key);
		if (it == values_.end()) {
			return scg::error::Error("Key `" + key + "` not found");
		}
		const auto& bs = it->second;
		scg::serialize::ReaderView reader(bs);
		return deserialize(t, reader);
	}

	friend inline uint32_t bit_size(const Context& ctx)
	{
		using scg::serialize::bit_size; // adl trickery

		return bit_size(ctx.values_);
	}

	template <typename WriterType>
	friend inline void serialize(WriterType& writer, const Context& ctx)
	{
		using scg::serialize::serialize;

		serialize(writer, ctx.values_);
	}

	template <typename ReaderType>
	friend inline error::Error deserialize(Context& ctx, ReaderType& reader)
	{
		using scg::serialize::deserialize;

		auto err = deserialize(ctx.values_, reader);
		if (!err) {
			ctx.applyReserved();
		}
		return err;
	}

private:

	static constexpr size_t RESERVED_SIZE = 8;

	void putReserved(const char* key, uint64_t n)
	{
		std::vector<uint8_t> val(RESERVED_SIZE);
		for (size_t i = 0; i < RESERVED_SIZE; ++i) {
			val[i] = static_cast<uint8_t>(n >> (8 * i));
		}
		values_[key] = std::move(val);
	}

	// takeReserved removes the entry with a reserved key and returns its value, or
	// 0 if there is none or it is malformed.
	uint64_t takeReserved(const char* key)
	{
		auto it = values_.find(key);
		if (it == values_.end()) {
			return 0;
		}
		uint64_t n = 0;
		if (it->second.size() == RESERVED_SIZE) {
			for (size_t i = 0; i < RESERVED_SIZE; ++i) {
				n |= uint64_t(it->second[i]) << (8 * i);
			}
		}
		values_.erase(it);
		return n;
	}

	// applyReserved takes the reserved entries out of the received metadata. A
	// deadline too far off to represent is dropped.
	void applyReserved()
	{
		schema_ = takeReserved(SCHEMA_KEY);
		uint64_t us = takeReserved(TIMEOUT_KEY);
		if (us == 0) {
			return;
		}
		auto now = std::chrono::system_clock::now();
		auto room = std::chrono::duration_cast<std::chrono::microseconds>((std::chrono::system_clock::time_point::max)() - now);
		if (us < static_cast<uint64_t>(room.count())) {
			setDeadline(now + std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::microseconds(us)));
		}
	}

	std::map<std::string, std::vector<uint8_t>> values_;
	std::chrono::system_clock::time_point deadline_;
	bool hasDeadline_;
	uint64_t schema_ = 0;
	std::shared_ptr<const std::atomic<bool>> cancelFlag_;
};

}
}
