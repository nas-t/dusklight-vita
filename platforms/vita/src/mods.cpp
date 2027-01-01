// What the mod loader needs from the system.
#include "platform.hpp"

#include "dusk/data.hpp"
#include "dusk/mods/loader/native_module.hpp"
#include "dusk/mods/manifest.hpp"

#include <borealis/io.hpp>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>

#include <stdexcept>
#include <utility>

namespace borealis::io {
RandomAccessFile::~RandomAccessFile() { close(); }

RandomAccessFile::RandomAccessFile(RandomAccessFile&& other) noexcept
    : m_handle{std::exchange(other.m_handle, -1)}, m_size{std::exchange(other.m_size, 0)} {}

RandomAccessFile& RandomAccessFile::operator=(RandomAccessFile&& other) noexcept {
    if (this != &other) {
        close();
        m_handle = std::exchange(other.m_handle, -1);
        m_size = std::exchange(other.m_size, 0);
    }
    return *this;
}

RandomAccessFile::OpenResult RandomAccessFile::open(const std::filesystem::path& path) {
    RandomAccessFile file;
    file.m_handle = sceIoOpen(path.c_str(), SCE_O_RDONLY, 0);
    SceIoStat info{};
    if (file.m_handle < 0 || sceIoGetstatByFd(file.m_handle, &info) < 0) {
        return {.status = Status::NotFound, .message = "Failed to open file"};
    }
    file.m_size = info.st_size;
    return {.status = Status::Ok, .file = std::move(file)};
}

RandomAccessFile::operator bool() const noexcept { return m_handle >= 0; }

size_t RandomAccessFile::read_at(uint64_t offset, std::span<std::byte> out, std::error_code& error) const noexcept {
    error.clear();
    const int read = sceIoPread(m_handle, out.data(), out.size(), SceOff(offset));
    if (read < 0) {
        error = std::make_error_code(std::errc::io_error);
        return 0;
    }
    return size_t(read);
}

bool RandomAccessFile::close() noexcept {
    const bool good = m_handle < 0 || sceIoClose(m_handle) >= 0;
    m_handle = -1;
    m_size = 0;
    return good;
}

// The system does not rename onto a file that is there
bool atomic_replace(const std::filesystem::path& source, const std::filesystem::path& target, std::string& error) {
    sceIoRemove(target.c_str());
    if (sceIoRename(source.c_str(), target.c_str()) < 0) {
        error = "Failed to replace file";
        return false;
    }
    return true;
}
}  // namespace borealis::io

namespace dusk::data {
std::string abbreviated_path_string(const std::filesystem::path& path) { return path.string(); }
}  // namespace dusk::data

namespace dusk::mods {
namespace loader {
NativeModule::NativeModule(const std::filesystem::path&) { throw std::runtime_error("no native code on the Vita"); }
NativeModule::~NativeModule() {}
void* NativeModule::LookupSymbol(const char*) const { return nullptr; }
}  // namespace loader

namespace manifest {
void initialize() {}
const std::vector<uint8_t>& image_build_id() {
    static const std::vector<uint8_t> none;
    return none;
}
ResolveStatus resolve(const char*, void**, HookSymbolFlags*) { return ResolveStatus::Unavailable; }
}  // namespace manifest
}  // namespace dusk::mods
