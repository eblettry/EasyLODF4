#include "util/ZipWriter.h"
#include "util/Files.h"

#include <algorithm>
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
	if (data.size() >= std::numeric_limits<uint32_t>::max())
		throw std::runtime_error("file too large for the zip: " + name);
	Entry e{name, static_cast<uint32_t>(crc32(0, data.data(), static_cast<uInt>(data.size()))), 0, static_cast<uint32_t>(data.size()), 0, kDeflate, 0x20};

	// Raw deflate (no zlib header), as zip stores it; kept stored when it does not shrink. Level 1:
	// block-compressed textures (most of the bytes) shrink almost as much as at 9, ten times faster.
	// Compressed outside the lock: several threads may add at once.
	std::vector<uint8_t> packed(compressBound(static_cast<uLong>(data.size())) + 64);
	z_stream z{};
	if (deflateInit2(&z, 1, Z_DEFLATED, -15, 9, Z_DEFAULT_STRATEGY) != Z_OK)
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
	std::lock_guard lock(mutex_);
	// Its folders first, each once, as entries of their own (Windows zip tools write them; some
	// extractors stumble without them).
	for (size_t slash = name.find('/'); slash != std::string::npos; slash = name.find('/', slash + 1)) {
		std::string folder = name.substr(0, slash + 1);
		if (folders_.insert(folder).second)
			writeLocal({std::move(folder), 0, 0, 0, 0, kStored, 0x10}, {});
	}
	writeLocal(std::move(e), body);
}

void ZipWriter::writeLocal(Entry e, std::span<const uint8_t> body)
{
	e.offset = offset_;
	const std::string& name = e.name;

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
	constexpr uint32_t k32 = 0xFFFFFFFF;
	std::vector<uint8_t> c;
	for (const auto& e : entries_) {
		const bool far = e.offset >= k32;  // its offset goes in a ZIP64 extra field
		put<uint32_t>(c, 0x02014b50);
		put<uint16_t>(c, far ? 45 : 20);  // made by
		put<uint16_t>(c, far ? 45 : 20);  // version needed
		put<uint16_t>(c, kUtf8Names);
		put<uint16_t>(c, e.method);
		put<uint16_t>(c, kDosTime);
		put<uint16_t>(c, kDosDate);
		put<uint32_t>(c, e.crc);
		put<uint32_t>(c, e.packed);
		put<uint32_t>(c, e.size);
		put<uint16_t>(c, static_cast<uint16_t>(e.name.size()));
		put<uint16_t>(c, far ? 12 : 0);  // extra
		put<uint16_t>(c, 0);             // comment
		put<uint16_t>(c, 0);             // disk
		put<uint16_t>(c, 0);             // internal attributes
		put<uint32_t>(c, e.attributes);  // external attributes
		put<uint32_t>(c, far ? k32 : static_cast<uint32_t>(e.offset));
		c.insert(c.end(), e.name.begin(), e.name.end());
		if (far) {
			put<uint16_t>(c, 0x0001);
			put<uint16_t>(c, 8);
			put<uint64_t>(c, e.offset);
		}
	}
	const uint64_t dirSize = c.size(), dirOffset = offset_;
	const bool zip64 = dirOffset >= k32 || dirSize >= k32 || entries_.size() >= 0xFFFF;
	if (zip64) {
		const uint64_t recordOffset = dirOffset + dirSize;
		put<uint32_t>(c, 0x06064b50);  // ZIP64 end of central directory record
		put<uint64_t>(c, 44);
		put<uint16_t>(c, 45);
		put<uint16_t>(c, 45);
		put<uint32_t>(c, 0);
		put<uint32_t>(c, 0);
		put<uint64_t>(c, entries_.size());
		put<uint64_t>(c, entries_.size());
		put<uint64_t>(c, dirSize);
		put<uint64_t>(c, dirOffset);
		put<uint32_t>(c, 0x07064b50);  // its locator
		put<uint32_t>(c, 0);
		put<uint64_t>(c, recordOffset);
		put<uint32_t>(c, 1);
	}
	const uint16_t count = static_cast<uint16_t>(std::min<size_t>(entries_.size(), 0xFFFF));
	put<uint32_t>(c, 0x06054b50);
	put<uint16_t>(c, 0);
	put<uint16_t>(c, 0);
	put<uint16_t>(c, count);
	put<uint16_t>(c, count);
	put<uint32_t>(c, dirSize >= k32 ? k32 : static_cast<uint32_t>(dirSize));
	put<uint32_t>(c, dirOffset >= k32 ? k32 : static_cast<uint32_t>(dirOffset));
	put<uint16_t>(c, 0);  // comment
	out_.write(reinterpret_cast<const char*>(c.data()), static_cast<std::streamsize>(c.size()));
	finishFile(out_, path_);
}


namespace {
	template <class T>
	T get(const uint8_t* p)
	{
		uint64_t v = 0;
		for (size_t i = 0; i < sizeof(T); ++i)
			v |= static_cast<uint64_t>(p[i]) << (8 * i);
		return static_cast<T>(v);
	}
}

std::string ZipWriter::verify(const std::filesystem::path& path)
{
	std::ifstream in(path, std::ios::binary);
	if (!in)
		return "cannot open it";
	in.seekg(0, std::ios::end);
	const uint64_t fileSize = static_cast<uint64_t>(in.tellg());
	auto readAt = [&](uint64_t at, size_t n) {
		std::vector<uint8_t> b(n);
		if (at + n > fileSize)
			return std::vector<uint8_t>{};
		in.seekg(static_cast<std::streamoff>(at));
		in.read(reinterpret_cast<char*>(b.data()), static_cast<std::streamsize>(n));
		if (!in)
			b.clear(), in.clear();
		return b;
	};
	if (fileSize < 22)
		return "too short";
	auto eocd = readAt(fileSize - 22, 22);  // written with no comment
	if (eocd.size() != 22 || get<uint32_t>(eocd.data()) != 0x06054b50)
		return "no end of central directory";
	uint64_t count = get<uint16_t>(eocd.data() + 10), dirSize = get<uint32_t>(eocd.data() + 12), dirOffset = get<uint32_t>(eocd.data() + 16);
	if (fileSize >= 22 + 20) {
		auto loc = readAt(fileSize - 22 - 20, 20);
		if (loc.size() == 20 && get<uint32_t>(loc.data()) == 0x07064b50) {
			auto rec = readAt(get<uint64_t>(loc.data() + 8), 56);
			if (rec.size() != 56 || get<uint32_t>(rec.data()) != 0x06064b50)
				return "bad ZIP64 end record";
			count = get<uint64_t>(rec.data() + 32);
			dirSize = get<uint64_t>(rec.data() + 40);
			dirOffset = get<uint64_t>(rec.data() + 48);
		}
	}
	auto dir = readAt(dirOffset, static_cast<size_t>(dirSize));
	if (dir.size() != dirSize)
		return "central directory outside the file";
	std::vector<uint8_t> chunk(1 << 20), outBuf(1 << 20);
	size_t p = 0;
	for (uint64_t i = 0; i < count; ++i) {
		if (p + 46 > dir.size() || get<uint32_t>(dir.data() + p) != 0x02014b50)
			return "central directory entry " + std::to_string(i) + " unreadable";
		const uint16_t method = get<uint16_t>(dir.data() + p + 10);
		const uint32_t crc = get<uint32_t>(dir.data() + p + 16), packed = get<uint32_t>(dir.data() + p + 20), size = get<uint32_t>(dir.data() + p + 24);
		const uint16_t nameLen = get<uint16_t>(dir.data() + p + 28), extraLen = get<uint16_t>(dir.data() + p + 30), commentLen = get<uint16_t>(dir.data() + p + 32);
		uint64_t offset = get<uint32_t>(dir.data() + p + 42);
		if (p + 46 + nameLen + extraLen + commentLen > dir.size())
			return "central directory entry " + std::to_string(i) + " cut off";
		const std::string name(reinterpret_cast<const char*>(dir.data() + p + 46), nameLen);
		for (size_t x = p + 46 + nameLen; x + 4 <= p + 46 + nameLen + extraLen;) {
			const uint16_t id = get<uint16_t>(dir.data() + x), len = get<uint16_t>(dir.data() + x + 2);
			if (id == 0x0001 && len >= 8 && offset == 0xFFFFFFFF)
				offset = get<uint64_t>(dir.data() + x + 4);
			x += 4 + len;
		}
		p += 46 + nameLen + extraLen + commentLen;
		auto local = readAt(offset, 30);
		if (local.size() != 30 || get<uint32_t>(local.data()) != 0x04034b50)
			return name + ": no local header where the directory says";
		const uint16_t lName = get<uint16_t>(local.data() + 26), lExtra = get<uint16_t>(local.data() + 28);
		if (readAt(offset + 30, lName) != std::vector<uint8_t>(name.begin(), name.end()) || get<uint32_t>(local.data() + 14) != crc ||
			get<uint32_t>(local.data() + 18) != packed || get<uint32_t>(local.data() + 22) != size)
			return name + ": local header differs from the directory";
		uint64_t at = offset + 30 + lName + lExtra, left = packed, produced = 0;
		uLong c = crc32(0, nullptr, 0);
		z_stream z{};
		if (method == kDeflate && inflateInit2(&z, -15) != Z_OK)
			return "zlib inflateInit2 failed";
		int r = Z_OK;
		while (left > 0) {
			const size_t n = static_cast<size_t>(std::min<uint64_t>(left, chunk.size()));
			in.seekg(static_cast<std::streamoff>(at));
			in.read(reinterpret_cast<char*>(chunk.data()), static_cast<std::streamsize>(n));
			if (!in) {
				in.clear();
				if (method == kDeflate)
					inflateEnd(&z);
				return name + ": data runs past the end of the file";
			}
			at += n;
			left -= n;
			if (method == kStored) {
				c = crc32(c, chunk.data(), static_cast<uInt>(n));
				produced += n;
				continue;
			}
			z.next_in = chunk.data();
			z.avail_in = static_cast<uInt>(n);
			do {
				z.next_out = outBuf.data();
				z.avail_out = static_cast<uInt>(outBuf.size());
				r = inflate(&z, Z_NO_FLUSH);
				if (r != Z_OK && r != Z_STREAM_END) {
					inflateEnd(&z);
					return name + ": compressed data is damaged";
				}
				const size_t got = outBuf.size() - z.avail_out;
				c = crc32(c, outBuf.data(), static_cast<uInt>(got));
				produced += got;
			} while (z.avail_out == 0 && r != Z_STREAM_END);
		}
		if (method == kDeflate) {
			inflateEnd(&z);
			if (r != Z_STREAM_END)
				return name + ": compressed data ends early";
		}
		if (produced != size || c != crc)
			return name + ": CRC or size does not match";
	}
	if (p != dir.size())
		return "central directory has more than its entries";
	return {};
}

}
