#include "util/ZipWriter.h"
#include "util/Files.h"

#include <limits>
#include <stdexcept>
#include <zlib.h>

namespace lodlite {

namespace {
	template <class T>
	void put(std::vector<uint8_t>& b, T v)
	{
		for (size_t i = 0; i < sizeof(T); ++i)
			b.push_back(static_cast<uint8_t>(static_cast<uint64_t>(v) >> (8 * i)));
	}
	constexpr uint16_t kStored = 0, kDeflate = 8;
	constexpr uint16_t kUtf8Names = 0x800;
	constexpr uint16_t kDosTime = 0, kDosDate = (2026 - 1980) << 9 | 1 << 5 | 1;  // fixed: output depends on content only
}

ZipWriter::ZipWriter(const std::filesystem::path& path) : path_(path), out_(createFile(path, true)) {}

void ZipWriter::add(const std::string& name, std::span<const uint8_t> data)
{
	if (data.size() > std::numeric_limits<uint32_t>::max() || entries_.size() >= 0xFFFF)
		throw std::runtime_error("zip limits exceeded at " + name);
	Entry e{name, static_cast<uint32_t>(crc32(0, data.data(), static_cast<uInt>(data.size()))), 0, static_cast<uint32_t>(data.size()), 0, kDeflate};

	// Raw deflate (no zlib header), as zip stores it; kept stored when it does not shrink.
	std::vector<uint8_t> packed(compressBound(static_cast<uLong>(data.size())) + 64);
	z_stream z{};
	if (deflateInit2(&z, 9, Z_DEFLATED, -15, 9, Z_DEFAULT_STRATEGY) != Z_OK)
		throw std::runtime_error("zlib deflateInit2 failed");
	z.next_in = const_cast<Bytef*>(data.data());
	z.avail_in = static_cast<uInt>(data.size());
	z.next_out = packed.data();
	z.avail_out = static_cast<uInt>(packed.size());
	const int r = deflate(&z, Z_FINISH);
	const size_t packedSize = z.total_out;
	deflateEnd(&z);
	if (r != Z_STREAM_END)
		throw std::runtime_error("zlib deflate failed for " + name);
	std::span<const uint8_t> body(packed.data(), packedSize);
	if (packedSize >= data.size()) {
		e.method = kStored;
		body = data;
	}
	e.packed = static_cast<uint32_t>(body.size());
	if (offset_ > std::numeric_limits<uint32_t>::max())
		throw std::runtime_error("zip larger than 4 GiB at " + name);
	e.offset = static_cast<uint32_t>(offset_);

	std::vector<uint8_t> h;
	put<uint32_t>(h, 0x04034b50);
	put<uint16_t>(h, 20);  // version needed
	put<uint16_t>(h, kUtf8Names);
	put<uint16_t>(h, e.method);
	put<uint16_t>(h, kDosTime);
	put<uint16_t>(h, kDosDate);
	put<uint32_t>(h, e.crc);
	put<uint32_t>(h, e.packed);
	put<uint32_t>(h, e.size);
	put<uint16_t>(h, static_cast<uint16_t>(name.size()));
	put<uint16_t>(h, 0);
	h.insert(h.end(), name.begin(), name.end());
	out_.write(reinterpret_cast<const char*>(h.data()), static_cast<std::streamsize>(h.size()));
	out_.write(reinterpret_cast<const char*>(body.data()), static_cast<std::streamsize>(body.size()));
	offset_ += h.size() + body.size();
	entries_.push_back(std::move(e));
}

void ZipWriter::finish()
{
	std::vector<uint8_t> c;
	for (const auto& e : entries_) {
		put<uint32_t>(c, 0x02014b50);
		put<uint16_t>(c, 20);  // made by
		put<uint16_t>(c, 20);  // version needed
		put<uint16_t>(c, kUtf8Names);
		put<uint16_t>(c, e.method);
		put<uint16_t>(c, kDosTime);
		put<uint16_t>(c, kDosDate);
		put<uint32_t>(c, e.crc);
		put<uint32_t>(c, e.packed);
		put<uint32_t>(c, e.size);
		put<uint16_t>(c, static_cast<uint16_t>(e.name.size()));
		put<uint16_t>(c, 0);  // extra
		put<uint16_t>(c, 0);  // comment
		put<uint16_t>(c, 0);  // disk
		put<uint16_t>(c, 0);  // internal attributes
		put<uint32_t>(c, 0);  // external attributes
		put<uint32_t>(c, e.offset);
		c.insert(c.end(), e.name.begin(), e.name.end());
	}
	if (offset_ + c.size() > std::numeric_limits<uint32_t>::max())
		throw std::runtime_error("zip larger than 4 GiB");
	const uint32_t dirSize = static_cast<uint32_t>(c.size());
	put<uint32_t>(c, 0x06054b50);
	put<uint16_t>(c, 0);
	put<uint16_t>(c, 0);
	put<uint16_t>(c, static_cast<uint16_t>(entries_.size()));
	put<uint16_t>(c, static_cast<uint16_t>(entries_.size()));
	put<uint32_t>(c, dirSize);
	put<uint32_t>(c, static_cast<uint32_t>(offset_));
	put<uint16_t>(c, 0);  // comment
	out_.write(reinterpret_cast<const char*>(c.data()), static_cast<std::streamsize>(c.size()));
	finishFile(out_, path_);
}

}
