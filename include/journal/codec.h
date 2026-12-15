/*
 * Copyright (c) 2026 Germán Méndez Bravo (Kronuz)
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#pragma once

#include <crc32c/crc32c.hh>

#include <array>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

namespace kronuz::journal {

class Corruption : public std::runtime_error {
public:
	using std::runtime_error::runtime_error;
};

// A persisted format's magic: its family, then its version in `digits` ASCII decimal digits, read
// apart. A build reads the versions [oldest, newest] (docs/mechanisms/compatibility.md).
struct Format {
	std::string_view family;
	unsigned digits = 0;
	std::uint32_t oldest = 0, newest = 0;
	std::size_t size() const noexcept { return family.size() + digits; }
	bool reads(std::uint32_t version) const noexcept { return version >= oldest && version <= newest; }
	std::string magic(std::uint32_t version) const {
		std::string bytes(family); bytes.resize(size(), '0');
		for (auto at = size(); at > family.size(); version /= 10) { bytes[--at] = static_cast<char>('0' + version % 10); }
		return bytes;
	}
	// The version `bytes` names when they open with this family and its digits; nullopt otherwise.
	std::optional<std::uint32_t> version(std::string_view bytes) const noexcept {
		if (bytes.size() < size() || bytes.substr(0, family.size()) != family) { return std::nullopt; }
		std::uint32_t version = 0;
		for (auto c : bytes.substr(family.size(), digits)) {
			if (c < '0' || c > '9') { return std::nullopt; }
			version = version * 10 + static_cast<std::uint32_t>(c - '0');
		}
		return version;
	}
	// The format a whole magic names: its trailing digits are the version, the only one read.
	static Format of(std::string_view magic) noexcept {
		auto end = magic.size();
		while (end && magic[end - 1] >= '0' && magic[end - 1] <= '9') { --end; }
		Format format{magic.substr(0, end), static_cast<unsigned>(magic.size() - end)};
		format.oldest = format.newest = format.version(magic).value_or(0);
		return format;
	}
};

// A version this build does not read: refused by name, the bytes left as they are. Never damage,
// so it is not a Corruption: no repair, quarantine, gap or cut follows it.
class Unsupported : public std::runtime_error {
public:
	Unsupported(const Format& format, std::uint32_t found)
		: std::runtime_error("unsupported " + format.magic(found) + ": this build reads " + format.magic(format.oldest) + " through " + format.magic(format.newest)),
		family_(format.family), found_(found), oldest_(format.oldest), newest_(format.newest) {}
	const std::string& family() const noexcept { return family_; }
	std::uint32_t found() const noexcept { return found_; }
	std::uint32_t oldest() const noexcept { return oldest_; }
	std::uint32_t newest() const noexcept { return newest_; }
private:
	std::string family_;
	std::uint32_t found_, oldest_, newest_;
};

// The version `bytes` names, refusing one outside the window; nullopt when they are not the family's.
inline std::optional<std::uint32_t> judge(const Format& format, std::string_view bytes) {
	const auto version = format.version(bytes);
	if (version && !format.reads(*version)) { throw Unsupported(format, *version); }
	return version;
}

// CRC-32C lives in the crc32c library; these names forward to it.
using Checksum = ::kronuz::crc32c::Crc32c;
inline std::uint32_t crc32c(std::string_view bytes) noexcept { return ::kronuz::crc32c::crc32c(bytes); }

inline void put32(std::string& bytes, std::uint32_t value) {
	for (unsigned i = 0; i < 4; ++i) { bytes.push_back(static_cast<char>(value >> (i * 8))); }
}
inline void put64(std::string& bytes, std::uint64_t value) {
	for (unsigned i = 0; i < 8; ++i) { bytes.push_back(static_cast<char>(value >> (i * 8))); }
}
inline std::uint32_t get32(std::string_view& bytes) {
	if (bytes.size() < 4) { throw Corruption("truncated integer"); }
	std::uint32_t value = 0;
	for (unsigned i = 0; i < 4; ++i) { value |= std::uint32_t(static_cast<unsigned char>(bytes[i])) << (i * 8); }
	bytes.remove_prefix(4);
	return value;
}
inline std::uint64_t get64(std::string_view& bytes) {
	if (bytes.size() < 8) { throw Corruption("truncated integer"); }
	std::uint64_t value = 0;
	for (unsigned i = 0; i < 8; ++i) { value |= std::uint64_t(static_cast<unsigned char>(bytes[i])) << (i * 8); }
	bytes.remove_prefix(8);
	return value;
}

} // namespace kronuz::journal
