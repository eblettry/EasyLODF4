#include "vfs/Ba2.h"
#include "vfs/AssetSource.h"
#include "util/Files.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <zlib.h>

namespace lodlite::vfs {

namespace {
	template <class T>
	T rd(std::span<const uint8_t> d, size_t off)
	{
		T v;
		std::memcpy(&v, d.data() + off, sizeof(T));
		return v;
	}
	template <class T>
	void put(std::vector<uint8_t>& out, size_t off, T v)
	{
		std::memcpy(out.data() + off, &v, sizeof(T));
	}

	constexpr size_t kHeaderSize = 24;        // magic, version, type, file count, name table offset
	constexpr size_t kGeneralRecord = 36;     // hashes, extension, flags, offset, packed, size, 0xBAADF00D
	constexpr size_t kTextureRecord = 24;     // hashes, extension, chunk count, dimensions, mips, format
	constexpr size_t kTextureChunk = 24;      // offset, packed, size, first/last mip, 0xBAADF00D
	constexpr uint32_t kMaxEntryBytes = 512u * 1024u * 1024u;

	const std::array<uint32_t, 256>& crcTable()
	{
		static const auto table = [] {
			std::array<uint32_t, 256> t{};
			for (uint32_t i = 0; i < 256; ++i) {
				uint32_t c = i;
				for (int k = 0; k < 8; ++k)
					c = (c & 1) ? (c >> 1) ^ 0xEDB88320u : c >> 1;
				t[i] = c;
			}
			return t;
		}();
		return table;
	}

	// DXGI_FORMAT values used below.
	enum : uint32_t {
		R8G8B8A8_UNORM = 28,
		R8_UNORM = 61,
		BC1_UNORM = 71, BC1_UNORM_SRGB = 72,
		BC2_UNORM = 74, BC2_UNORM_SRGB = 75,
		BC3_UNORM = 77, BC3_UNORM_SRGB = 78,
		BC4_UNORM = 80, BC4_SNORM = 81,
		BC5_UNORM = 83, BC5_SNORM = 84,
		B8G8R8A8_UNORM = 87, B8G8R8X8_UNORM = 88,
		BC6H_UF16 = 95, BC6H_SF16 = 96,
		BC7_UNORM = 98, BC7_UNORM_SRGB = 99,
	};

	// Bytes per 4x4 block for block-compressed formats, 0 otherwise.
	uint32_t blockBytes(uint32_t f)
	{
		switch (f) {
		case BC1_UNORM: case BC1_UNORM_SRGB: case BC4_UNORM: case BC4_SNORM:
			return 8;
		case BC2_UNORM: case BC2_UNORM_SRGB: case BC3_UNORM: case BC3_UNORM_SRGB:
		case BC5_UNORM: case BC5_SNORM: case BC6H_UF16: case BC6H_SF16: case BC7_UNORM: case BC7_UNORM_SRGB:
			return 16;
		default:
			return 0;
		}
	}

	// Bits per pixel for the uncompressed formats written with a legacy header, 0 otherwise.
	uint32_t legacyBits(uint32_t f)
	{
		switch (f) {
		case R8G8B8A8_UNORM: case B8G8R8A8_UNORM: case B8G8R8X8_UNORM:
			return 32;
		case R8_UNORM:
			return 8;
		default:
			return 0;
		}
	}

	constexpr uint32_t fourCC(const char (&s)[5]) { return uint32_t(uint8_t(s[0])) | uint32_t(uint8_t(s[1])) << 8 | uint32_t(uint8_t(s[2])) << 16 | uint32_t(uint8_t(s[3])) << 24; }
}

uint32_t Ba2::hash(std::string_view lowered)
{
	const auto& t = crcTable();
	uint32_t h = 0;
	for (unsigned char c : lowered)
		h = (h >> 8) ^ t[(h ^ c) & 0xFF];
	return h;
}

std::vector<uint8_t> ddsHeader(uint32_t format, uint32_t width, uint32_t height, uint32_t mips, bool cubemap)
{
	// DDSD_CAPS | HEIGHT | WIDTH | PIXELFORMAT, DDSCAPS_TEXTURE, DDPF_* and DDSCAPS2_CUBEMAP_ALLFACES.
	constexpr uint32_t kCaps = 0x1, kHeight = 0x2, kWidth = 0x4, kPitch = 0x8, kPixelFormat = 0x1000, kMipCount = 0x20000, kLinearSize = 0x80000;
	constexpr uint32_t kCapsComplex = 0x8, kCapsTexture = 0x1000, kCapsMipmap = 0x400000, kCubeAllFaces = 0xFE00;
	constexpr uint32_t kAlphaPixels = 0x1, kFourCC = 0x4, kRgb = 0x40, kLuminance = 0x20000;

	uint32_t pfFlags = 0, pfFourCC = 0, bits = 0, r = 0, g = 0, b = 0, a = 0;
	switch (format) {
	case BC1_UNORM: pfFlags = kFourCC, pfFourCC = fourCC("DXT1"); break;
	case BC2_UNORM: pfFlags = kFourCC, pfFourCC = fourCC("DXT3"); break;
	case BC3_UNORM: pfFlags = kFourCC, pfFourCC = fourCC("DXT5"); break;
	case BC4_UNORM: pfFlags = kFourCC, pfFourCC = fourCC("ATI1"); break;
	case BC5_UNORM: pfFlags = kFourCC, pfFourCC = fourCC("ATI2"); break;
	case B8G8R8A8_UNORM: pfFlags = kRgb | kAlphaPixels, bits = 32, r = 0x00FF0000, g = 0x0000FF00, b = 0x000000FF, a = 0xFF000000; break;
	case B8G8R8X8_UNORM: pfFlags = kRgb, bits = 32, r = 0x00FF0000, g = 0x0000FF00, b = 0x000000FF; break;
	case R8G8B8A8_UNORM: pfFlags = kRgb | kAlphaPixels, bits = 32, r = 0x000000FF, g = 0x0000FF00, b = 0x00FF0000, a = 0xFF000000; break;
	case R8_UNORM: pfFlags = kLuminance, bits = 8, r = 0xFF; break;
	default: pfFlags = kFourCC, pfFourCC = fourCC("DX10"); break;  // sRGB, BC6H, BC7, SNORM and anything else
	}
	const bool dx10 = pfFourCC == fourCC("DX10");

	std::vector<uint8_t> h(4 + 124 + (dx10 ? 20 : 0), 0);
	put<uint32_t>(h, 0, fourCC("DDS "));
	uint32_t flags = kCaps | kHeight | kWidth | kPixelFormat | kMipCount;
	uint32_t pitch = 0;
	if (const uint32_t bb = blockBytes(format)) {
		flags |= kLinearSize;
		pitch = std::max(1u, (width + 3) / 4) * std::max(1u, (height + 3) / 4) * bb;
	} else if (const uint32_t bpp = legacyBits(format)) {
		flags |= kPitch;
		pitch = (width * bpp + 7) / 8;
	}
	put<uint32_t>(h, 4, 124);
	put<uint32_t>(h, 8, flags);
	put<uint32_t>(h, 12, height);
	put<uint32_t>(h, 16, width);
	put<uint32_t>(h, 20, pitch);
	put<uint32_t>(h, 28, std::max(1u, mips));
	put<uint32_t>(h, 76, 32);  // DDS_PIXELFORMAT
	put<uint32_t>(h, 80, pfFlags);
	put<uint32_t>(h, 84, pfFourCC);
	put<uint32_t>(h, 88, bits);
	put<uint32_t>(h, 92, r);
	put<uint32_t>(h, 96, g);
	put<uint32_t>(h, 100, b);
	put<uint32_t>(h, 104, a);
	put<uint32_t>(h, 108, kCapsTexture | (mips > 1 || cubemap ? kCapsComplex : 0) | (mips > 1 ? kCapsMipmap : 0));
	put<uint32_t>(h, 112, cubemap ? kCubeAllFaces : 0);
	if (dx10) {
		put<uint32_t>(h, 128, format);
		put<uint32_t>(h, 132, 3);                 // D3D10_RESOURCE_DIMENSION_TEXTURE2D
		put<uint32_t>(h, 136, cubemap ? 0x4 : 0); // DDS_RESOURCE_MISC_TEXTURECUBE
		put<uint32_t>(h, 140, 1);                 // array size (cube maps count six faces as one)
	}
	return h;
}

std::optional<Ba2> Ba2::open(const std::filesystem::path& path)
{
	Ba2 a;
	a.name_ = pathU8(path.filename());
	a.file_ = MappedFile(path);
	auto b = a.file_.bytes();
	if (!a.file_.ok() || b.size() < kHeaderSize || std::memcmp(b.data(), "BTDX", 4) != 0)
		return std::nullopt;
	// 1: Fallout 4 as released; 7, 8: the next-gen update (same layout). 2 and 3 are Starfield's.
	const uint32_t version = rd<uint32_t>(b, 4);
	if (version != 1 && version != 7 && version != 8)
		return std::nullopt;
	if (std::memcmp(b.data() + 8, "DX10", 4) == 0)
		a.textures_ = true;
	else if (std::memcmp(b.data() + 8, "GNRL", 4) != 0)
		return std::nullopt;
	const uint32_t files = rd<uint32_t>(b, 12);
	const uint64_t nameTable = rd<uint64_t>(b, 16);
	if (nameTable < kHeaderSize || nameTable > b.size() || files > (nameTable - kHeaderSize) / (a.textures_ ? kTextureRecord : kGeneralRecord))
		return std::nullopt;

	std::vector<Entry> entries;
	entries.reserve(files);
	size_t off = kHeaderSize;
	for (uint32_t i = 0; i < files; ++i) {
		if (!a.textures_) {
			const uint32_t first = static_cast<uint32_t>(a.chunks_.size());
			a.chunks_.push_back({rd<uint64_t>(b, off + 16), rd<uint32_t>(b, off + 24), rd<uint32_t>(b, off + 28)});
			entries.push_back({first, 1, kNoTexture});
			off += kGeneralRecord;
			continue;
		}
		if (off + kTextureRecord > nameTable)
			return std::nullopt;
		const uint8_t count = b[off + 13];
		Texture t{rd<uint16_t>(b, off + 18), rd<uint16_t>(b, off + 16), b[off + 20], b[off + 21], b[off + 22]};
		off += kTextureRecord;
		if (size_t(count) * kTextureChunk > nameTable - off)
			return std::nullopt;
		const uint32_t first = static_cast<uint32_t>(a.chunks_.size());
		for (uint8_t k = 0; k < count; ++k, off += kTextureChunk)
			a.chunks_.push_back({rd<uint64_t>(b, off), rd<uint32_t>(b, off + 8), rd<uint32_t>(b, off + 12)});
		entries.push_back({first, count, static_cast<uint32_t>(a.textureInfo_.size())});
		a.textureInfo_.push_back(t);
	}

	// Name table: per file, a 16-bit length and the path (no terminator), in record order.
	size_t nameOff = static_cast<size_t>(nameTable);
	for (auto& e : entries) {
		if (b.size() - nameOff < 2)
			return std::nullopt;
		const uint16_t len = rd<uint16_t>(b, nameOff);
		nameOff += 2;
		if (b.size() - nameOff < len)
			return std::nullopt;
		std::string n(reinterpret_cast<const char*>(b.data() + nameOff), len);
		nameOff += len;
		a.files_.emplace(normalizePath(n), e);
	}
	return a;
}

std::optional<std::vector<uint8_t>> Ba2::read(const std::string& normalized) const
{
	auto it = files_.find(normalized);
	if (it == files_.end())
		return std::nullopt;
	const Entry& e = it->second;
	auto b = file_.bytes();
	try {
		std::vector<uint8_t> out;
		if (e.texture != kNoTexture) {
			const Texture& t = textureInfo_[e.texture];
			out = ddsHeader(t.format, t.width, t.height, t.mips, t.flags & 1);
		}
		uint64_t total = out.size();
		for (uint32_t k = 0; k < e.chunkCount; ++k)
			total += chunks_[e.firstChunk + k].size;
		if (total > kMaxEntryBytes)
			return std::nullopt;
		out.reserve(static_cast<size_t>(total));
		for (uint32_t k = 0; k < e.chunkCount; ++k) {
			const Chunk& c = chunks_[e.firstChunk + k];
			const uint64_t stored = c.packed ? c.packed : c.size;
			if (c.offset > b.size() || stored > b.size() - c.offset)
				return std::nullopt;
			const uint8_t* src = b.data() + c.offset;
			const size_t at = out.size();
			if (!c.packed) {
				out.insert(out.end(), src, src + c.size);
				continue;
			}
			out.resize(at + c.size);
			uLongf len = c.size;
			if (uncompress(out.data() + at, &len, src, static_cast<uLong>(c.packed)) != Z_OK || len != c.size)
				return std::nullopt;
		}
		return out;
	} catch (const std::bad_alloc&) {
		return std::nullopt;
	}
}

}
