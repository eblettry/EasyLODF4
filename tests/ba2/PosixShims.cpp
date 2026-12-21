// Linux stand-ins for the Windows-only pieces Ba2.cpp links against, so the reader can be built
// and checked outside Windows. Not part of the shipped build.
#include "util/MappedFile.h"
#include "util/Text.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <string>
#include <utility>

namespace lodlite {

MappedFile::MappedFile(const std::filesystem::path& path)
{
	const int fd = ::open(path.c_str(), O_RDONLY);
	if (fd < 0)
		return;
	struct stat st{};
	if (fstat(fd, &st) != 0) {
		::close(fd);
		return;
	}
	size_ = static_cast<size_t>(st.st_size);
	if (size_ == 0) {
		::close(fd);
		ok_ = true;
		return;
	}
	void* p = mmap(nullptr, size_, PROT_READ, MAP_PRIVATE, fd, 0);
	::close(fd);
	if (p == MAP_FAILED)
		return;
	map_ = p;
	data_ = static_cast<const uint8_t*>(p);
	ok_ = true;
}
MappedFile::~MappedFile() { close(); }
MappedFile::MappedFile(MappedFile&& o) noexcept { *this = std::move(o); }
MappedFile& MappedFile::operator=(MappedFile&& o) noexcept
{
	if (this != &o) {
		close();
		std::swap(map_, o.map_);
		std::swap(data_, o.data_);
		std::swap(size_, o.size_);
		std::swap(ok_, o.ok_);
	}
	return *this;
}
void MappedFile::close()
{
	if (map_)
		munmap(map_, size_);
	map_ = nullptr;
	data_ = nullptr;
	size_ = 0;
	ok_ = false;
}

namespace vfs {
	// Same as Mo2Assets.cpp.
	std::string normalizePath(std::string_view path)
	{
		std::string r = lowerPath(path);
		while (r.starts_with('\\'))
			r.erase(0, 1);
		if (r.starts_with("data\\"))
			r.erase(0, 5);
		return r;
	}
}

}
