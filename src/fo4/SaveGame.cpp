// SPDX-License-Identifier: GPL-3.0-or-later
#include "SaveGame.h"

#include <zlib.h>

#include <cstring>
#include <fstream>
#include <iterator>
#include <span>
#include <stdexcept>

namespace lodlite::fo4 {

namespace {

struct Reader {
	std::span<const uint8_t> d;
	size_t o = 0;
	void need(size_t n) const
	{
		if (n > d.size() || o > d.size() - n)
			throw std::runtime_error("truncated save");
	}
	template <class T>
	T get()
	{
		need(sizeof(T));
		T v;
		std::memcpy(&v, d.data() + o, sizeof(T));
		o += sizeof(T);
		return v;
	}
	std::string wstring()  // uint16 length, then that many bytes
	{
		const uint16_t n = get<uint16_t>();
		need(n);
		std::string s(reinterpret_cast<const char*>(d.data() + o), n);
		o += n;
		return s;
	}
	void seek(size_t to)
	{
		if (to > d.size())
			throw std::runtime_error("bad offset in save");
		o = to;
	}
};

// Change form flags (as the game's own constants are named by the modding tools).
constexpr uint32_t kChangeFormFlags = 0x00000001;  // the form's record flags changed
constexpr uint32_t kRefrMove = 0x00000002, kRefrHavokMove = 0x00000004, kRefrCellChanged = 0x00000008;
constexpr uint32_t kRefrPromoted = 0x02000000;

}  // namespace

std::optional<SaveGame> readSave(const std::filesystem::path& path, std::string* error)
{
	auto fail = [&](const std::string& why) -> std::optional<SaveGame> {
		if (error)
			*error = why;
		return std::nullopt;
	};
	std::ifstream in(path, std::ios::binary);
	if (!in)
		return fail("cannot open the save");
	const std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), {});
	try {
		Reader r{bytes};
		r.need(12);
		if (std::memcmp(bytes.data(), "FO4_SAVEGAME", 12) != 0)
			return fail("not a Fallout 4 save");
		r.o = 12;
		SaveGame s;
		const uint32_t headerSize = r.get<uint32_t>();
		const size_t headerStart = r.o;
		const uint32_t version = r.get<uint32_t>();
		if (version < 11)
			return fail("save version " + std::to_string(version) + " is too old");
		s.saveNumber = r.get<uint32_t>();
		s.player = r.wstring();
		r.get<uint32_t>();  // level
		s.location = r.wstring();
		r.wstring();  // game time
		r.wstring();  // race
		r.get<uint16_t>();  // sex
		r.get<float>();
		r.get<float>();      // experience, needed
		r.get<uint64_t>();   // FILETIME
		const uint32_t shotW = r.get<uint32_t>(), shotH = r.get<uint32_t>();
		r.seek(headerStart + headerSize);
		r.need(static_cast<size_t>(shotW) * shotH * 4);
		r.o += static_cast<size_t>(shotW) * shotH * 4;  // screenshot, RGBA

		const uint8_t formVersion = r.get<uint8_t>();
		r.wstring();  // game version
		const uint32_t pluginInfoSize = r.get<uint32_t>();
		const size_t pluginStart = r.o;
		const uint8_t full = r.get<uint8_t>();
		for (int i = 0; i < full; ++i)
			s.fullPlugins.push_back(r.wstring());
		if (formVersion >= 68 && r.o < pluginStart + pluginInfoSize) {
			const uint16_t light = r.get<uint16_t>();
			for (int i = 0; i < light; ++i)
				s.lightPlugins.push_back(r.wstring());
		}
		r.seek(pluginStart + pluginInfoSize);

		// File location table.
		const uint32_t formIdArrayOffset = r.get<uint32_t>();
		r.get<uint32_t>();  // unknown table 3
		r.get<uint32_t>();
		r.get<uint32_t>();  // global data tables 1, 2
		const uint32_t changeFormsOffset = r.get<uint32_t>();
		r.get<uint32_t>();  // global data table 3
		r.get<uint32_t>();
		r.get<uint32_t>();
		r.get<uint32_t>();  // their counts
		const uint32_t changeFormCount = r.get<uint32_t>();

		r.seek(formIdArrayOffset);
		const uint32_t idCount = r.get<uint32_t>();
		r.need(static_cast<size_t>(idCount) * 4);
		std::vector<uint32_t> formIds(idCount);
		std::memcpy(formIds.data(), bytes.data() + r.o, static_cast<size_t>(idCount) * 4);

		// A 3-byte reference: top 2 bits say how to read the rest.
		auto refId = [&](const uint8_t* b) -> uint32_t {
			const uint32_t v = (uint32_t(b[0]) << 16) | (uint32_t(b[1]) << 8) | b[2];
			const uint32_t value = v & 0x3FFFFF;
			switch (v >> 22) {
			case 0: return value && value <= formIds.size() ? formIds[value - 1] : 0;  // index into the FormID array
			case 1: return value;                                                       // Fallout4.esm
			case 2: return 0xFF000000 | value;                                          // made in game
			default: return 0;
			}
		};

		r.seek(changeFormsOffset);
		std::vector<uint8_t> raw;
		for (uint32_t i = 0; i < changeFormCount; ++i) {
			r.need(3);
			const uint32_t id = refId(bytes.data() + r.o);
			r.o += 3;
			const uint32_t changeFlags = r.get<uint32_t>();
			const uint8_t typeByte = r.get<uint8_t>();
			r.get<uint8_t>();  // version
			uint32_t length = 0, uncompressed = 0;
			switch (typeByte >> 6) {
			case 0: length = r.get<uint8_t>(); uncompressed = r.get<uint8_t>(); break;
			case 1: length = r.get<uint16_t>(); uncompressed = r.get<uint16_t>(); break;
			default: length = r.get<uint32_t>(); uncompressed = r.get<uint32_t>(); break;
			}
			r.need(length);
			const uint8_t* data = bytes.data() + r.o;
			r.o += length;
			++s.changeForms;
			// Placed objects (REFR, type 0): made in game, or whose flags changed.
			const bool made = id && (id >> 24) == 0xFF;
			if ((typeByte & 0x3F) != 0 || !id || (!made && !(changeFlags & kChangeFormFlags)))
				continue;
			std::span<const uint8_t> body(data, length);
			if (uncompressed) {
				raw.resize(uncompressed);
				uLongf n = uncompressed;
				if (uncompress(raw.data(), &n, data, length) != Z_OK || n != uncompressed) {
					++s.unreadable;
					continue;
				}
				body = raw;
			}
			// The position block before the flags: cell + position + rotation (27 bytes), with
			// the original worldspace and cell when promoted or moved to another cell (34); for
			// an object made in game, its base object after a byte (31).
			size_t skip = 0;
			if (made) {
				if (body.size() < 31) {
					++s.unreadable;
					continue;
				}
				SaveGame::Created c;
				c.id = id;
				c.cell = refId(body.data());
				std::memcpy(c.pos, body.data() + 3, 12);
				std::memcpy(c.rot, body.data() + 15, 12);
				c.base = refId(body.data() + 28);
				if ((changeFlags & kChangeFormFlags) && body.size() >= 35)
					std::memcpy(&c.flags, body.data() + 31, 4);
				if (c.cell && c.base)
					s.created.push_back(c);
				continue;
			}
			if (changeFlags & (kRefrPromoted | kRefrCellChanged))
				skip = 34;
			else if (changeFlags & (kRefrMove | kRefrHavokMove))
				skip = 27;
			if (body.size() < skip + 4) {
				++s.unreadable;
				continue;
			}
			uint32_t flags;
			std::memcpy(&flags, body.data() + skip, 4);
			s.refFlags[id] = flags;
		}
		return s;
	} catch (const std::exception& e) {
		return fail(e.what());
	}
}

std::filesystem::path newestSave(const std::filesystem::path& folder)
{
	std::error_code ec;
	std::filesystem::path best;
	std::filesystem::file_time_type bestTime{};
	for (const auto& e : std::filesystem::directory_iterator(folder, ec)) {
		if (!e.is_regular_file(ec))
			continue;
		auto ext = e.path().extension().string();
		for (auto& c : ext)
			c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		if (ext != ".fos")
			continue;
		const auto t = e.last_write_time(ec);
		if (!ec && (best.empty() || t > bestTime)) {
			best = e.path();
			bestTime = t;
		}
	}
	return best;
}

}  // namespace lodlite::fo4
