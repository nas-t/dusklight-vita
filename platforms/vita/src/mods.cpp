// What the mod loader needs from the system, and the way to hook functions of the game.
#include "platform.hpp"

#include "dusk/data.hpp"
#include "dusk/mods/loader/native_module.hpp"
#include "dusk/mods/loader/prepatch.hpp"
#include "dusk/mods/manifest.hpp"

#include <borealis/io.hpp>
#include <fmt/format.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/modulemgr.h>

#include <atomic>
#include <cstring>
#include <memory>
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

// Made by mods.py: a branch at the start of each function leads to its gate, which goes on to what the slot holds, or back
extern "C" {
extern const char dusk_gates[];
extern void* dusk_slots[];
extern const uint32_t dusk_gate_count;
extern const uint8_t dusk_build_id[16];
}

namespace dusk::mods {
namespace loader {
namespace {
// What the start of a mod gets, see mod_start.cpp
struct ModStart {
    void* (*lookup)(const char* name);
};

struct Module {
    SceUID id;
    ModStart start;
};
}  // namespace

NativeModule::NativeModule() noexcept : handle(nullptr) {}

NativeModule::NativeModule(NativeModule&& other) noexcept : handle(std::exchange(other.handle, nullptr)) {}

NativeModule& NativeModule::operator=(NativeModule&& other) noexcept {
    std::swap(handle, other.handle);
    return *this;
}

NativeModule::NativeModule(const std::filesystem::path& path) {
    auto module = std::make_unique<Module>();
    ModStart* start = &module->start;
    int status = 0;
    module->id = sceKernelLoadStartModule(path.c_str(), sizeof(start), &start, 0, nullptr, &status);
    if (module->id < 0) {
        // Mostly because the mod uses something that this version of the game does not have
        throw std::runtime_error(fmt::format("the system refuses it (0x{:08X}), perhaps it is for another version of the game", uint32_t(module->id)));
    }
    handle = module.release();
}

NativeModule::~NativeModule() {
    if (auto* module = static_cast<Module*>(handle)) {
        const int result = sceKernelStopUnloadModule(module->id, 0, nullptr, 0, nullptr, nullptr);
        if (result < 0) {
            vita::log("mods: unloading: 0x%08X", result);
        }
        delete module;
    }
}

void* NativeModule::LookupSymbol(const char* name) const {
    const auto lookup = static_cast<Module*>(handle)->start.lookup;
    return lookup ? lookup(name) : nullptr;
}
}  // namespace loader

namespace prepatch {
namespace {
constexpr uintptr_t GATE = 24, BACK = 16;  // As in mods.py
}

void initialize() {}
bool available() { return true; }
const char* unavailable_reason() { return ""; }

std::optional<Site> lookup(void* target) {
    const uintptr_t address = uintptr_t(target) & ~1;
    if (!(uintptr_t(target) & 1)) {
        return std::nullopt;  // Not Thumb
    }
    const auto* code = reinterpret_cast<const uint16_t*>(address);
    if ((code[0] & 0xF800) != 0xF000 || (code[1] & 0xD000) != 0x9000) {  // b.w
        return std::nullopt;
    }
    const uint32_t s = code[0] >> 10 & 1, i1 = ~(code[1] >> 13 ^ s) & 1, i2 = ~(code[1] >> 11 ^ s) & 1;
    int32_t distance = s << 24 | i1 << 23 | i2 << 22 | (code[0] & 0x3FF) << 12 | (code[1] & 0x7FF) << 1;
    distance = distance << 7 >> 7;
    const uintptr_t first = uintptr_t(dusk_gates) & ~1, gate = address + 4 + distance;
    if (gate < first || gate >= first + dusk_gate_count * GATE || (gate - first) % GATE) {
        return std::nullopt;
    }
    return Site{&dusk_slots[(gate - first) / GATE], reinterpret_cast<void*>(gate + BACK + 1)};
}

void publish(const Site& site, void* trampoline) {
    std::atomic_ref slot{*site.slot};
    slot.store(trampoline, std::memory_order_release);
}
}  // namespace prepatch

// The names of all functions are in a file, which is only read while mods are loaded
namespace manifest {
namespace {
struct Header {
    uint8_t build[16];
    uint32_t count, gates, slots, unused;  // Where the linker put the gates and slots
};
struct Row {
    uint64_t hash;
    uint32_t address, flags;
};
constexpr uint32_t AMBIGUOUS = 1u << 31, WRITABLE = 1u << 30;
borealis::io::RandomAccessFile file;
Header header;
}  // namespace

void initialize() {
    if (file) {
        return;
    }
    std::error_code error;
    file = borealis::io::RandomAccessFile::open("app0:symbols.bin").file;
    if (!file || file.read_at(0, std::as_writable_bytes(std::span(&header, 1)), error) != sizeof(header) ||
        memcmp(header.build, dusk_build_id, sizeof(header.build)) != 0) {
        vita::log("mods: symbols.bin is missing or of another build");
        file.close();
    }
}

bool available() { return bool(file); }

const std::vector<uint8_t>& image_build_id() {
    static const std::vector<uint8_t> id(dusk_build_id, dusk_build_id + sizeof(dusk_build_id));
    return id;
}

ResolveStatus resolve(const char* name, void** out, HookSymbolFlags* flags) {
    if (!file) {
        return ResolveStatus::Unavailable;
    }
    uint64_t hash = 0xcbf29ce484222325;
    for (const char* c = name; *c; c++) {
        hash = (hash ^ uint8_t(*c)) * 0x100000001b3;
    }
    for (uint32_t low = 0, high = header.count; low < high;) {
        const uint32_t middle = (low + high) / 2;
        Row row;
        std::error_code error;
        if (file.read_at(sizeof(Header) + uint64_t(middle) * sizeof(Row), std::as_writable_bytes(std::span(&row, 1)), error) != sizeof(row)) {
            break;
        }
        if (row.hash < hash) {
            low = middle + 1;
        } else if (row.hash > hash) {
            high = middle;
        } else if (row.flags & AMBIGUOUS) {
            return ResolveStatus::Ambiguous;
        } else {
            const uint32_t base = row.flags & WRITABLE ? uintptr_t(dusk_slots) - header.slots : (uintptr_t(dusk_gates) & ~1) - header.gates;
            *out = reinterpret_cast<void*>(row.address + base + (row.flags & HOOK_SYMBOL_CODE));  // Bit 0: Thumb
            if (flags) {
                *flags = HookSymbolFlags(row.flags & (HOOK_SYMBOL_CODE | HOOK_SYMBOL_DATA));
            }
            return ResolveStatus::Ok;
        }
    }
    return ResolveStatus::NotFound;
}

bool has_inline_sites(const void*, const char**) { return false; }
}  // namespace manifest
}  // namespace dusk::mods
