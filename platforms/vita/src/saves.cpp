// Takes over saved games of other ports of Twilight Princess to the Vita, which are based on Dusklight as well and use
// the same files (.gci, also used by Dolphin and by Dusklight on a PC). Their own files are only read.

#include "platform.hpp"

#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

namespace vita {
namespace {
constexpr size_t kHeader = 64, kBlock = 8192;
constexpr const char* kSaveName = "gczelda2";
constexpr const char* kOtherPorts[] = {
    "ux0:data/twilight-vita",          // DuskOnVita
    "ux0:data/TwilitRealm/Dusklight",  // tp-vita, and other builds that keep Dusklight's own folder
};

struct Save {
    std::string path;
    std::vector<uint8_t> data;
    uint32_t time = 0;  // When the game was saved, in seconds since 2000
};

uint32_t big(const uint8_t* p, int size) {
    uint32_t value = 0;
    for (int i = 0; i < size; i++) value = value << 8 | p[i];
    return value;
}

bool exists(const std::string& path) {
    SceIoStat stat;
    return sceIoGetstat(path.c_str(), &stat) >= 0;
}

bool readFile(const std::string& path, std::vector<uint8_t>& data) {
    SceIoStat stat;
    if (sceIoGetstat(path.c_str(), &stat) < 0 || stat.st_size < SceOff(kHeader + kBlock) || stat.st_size > SceOff(kHeader + 2043 * kBlock)) {
        return false;
    }
    const SceUID file = sceIoOpen(path.c_str(), SCE_O_RDONLY, 0);
    if (file < 0) {
        return false;
    }
    data.resize(stat.st_size);
    size_t done = 0;
    while (done < data.size()) {
        const int n = sceIoRead(file, data.data() + done, data.size() - done);
        if (n <= 0) break;
        done += n;
    }
    sceIoClose(file);
    return done == data.size();
}

// Under another name first, so that a file is either complete or not there. sceIoRename does not replace files.
bool writeFile(const std::string& path, const std::vector<uint8_t>& data) {
    const std::string part = path + ".part";
    const SceUID file = sceIoOpen(part.c_str(), SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (file < 0) {
        return false;
    }
    size_t done = 0;
    while (done < data.size()) {
        const int n = sceIoWrite(file, data.data() + done, data.size() - done);
        if (n <= 0) break;
        done += n;
    }
    const bool good = done == data.size() && sceIoSyncByFd(file, 0) >= 0;
    const bool closed = sceIoClose(file) >= 0;
    if (closed && good) sceIoRemove(path.c_str());
    if (!closed || !good || sceIoRename(part.c_str(), path.c_str()) < 0) {
        sceIoRemove(part.c_str());
        return false;
    }
    return true;
}

// The latest save in a folder that belongs to this disc
Save latest(const std::string& folder, const std::string& game, const std::string& maker) {
    Save best;
    const SceUID dir = sceIoDopen(folder.c_str());
    if (dir < 0) {
        return best;
    }
    SceIoDirent entry = {};
    while (sceIoDread(dir, &entry) > 0) {
        std::string name = entry.d_name;
        std::transform(name.begin(), name.end(), name.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; });
        if (!SCE_S_ISREG(entry.d_stat.st_mode) || !name.ends_with(".gci")) continue;
        Save save;
        save.path = folder + "/" + entry.d_name;
        if (!readFile(save.path, save.data)) {
            log("saves: cannot use %s, its size is wrong", save.path.c_str());
            continue;
        }
        const uint8_t* p = save.data.data();
        if (memcmp(p, game.data(), 4) != 0 || memcmp(p + 4, maker.data(), 2) != 0 ||
            strncmp(reinterpret_cast<const char*>(p + 8), kSaveName, 32) != 0) {
            log("saves: %s is not from this version of the game", save.path.c_str());
            continue;
        }
        if (save.data.size() != kHeader + big(p + 0x38, 2) * kBlock) {
            log("saves: %s is damaged", save.path.c_str());
            continue;
        }
        save.time = big(p + 0x28, 4);
        if (best.data.empty() || save.time > best.time) best = std::move(save);
    }
    sceIoDclose(dir);
    return best;
}
}  // namespace

// Before the memory card is opened. What lies in import/ always counts, and the save it replaces is kept. The saves of the
// other ports only count as long as there is none here.
void importSaves(const char* gameName, const char* company) {
    const std::string game(gameName, 4), maker(company, 2);
    const std::string region = game[3] == 'P' ? "EUR" : game[3] == 'J' ? "JAP" : "USA";
    const std::string card = DATA_DIR "/" + region + "/Card A", imports = DATA_DIR "/import";
    const std::string own = card + "/" + maker + "-" + game + "-" + kSaveName + ".gci";
    sceIoMkdir(imports.c_str(), 0777);

    Save save = latest(imports, game, maker);
    const bool wanted = !save.data.empty(), present = exists(own);
    if (!wanted) {
        if (present) {
            return;
        }
        for (const char* port : kOtherPorts) {
            Save other = latest(std::string(port) + "/" + region + "/Card A", game, maker);
            if (!other.data.empty() && (save.data.empty() || other.time > save.time)) save = std::move(other);
        }
        if (save.data.empty()) {
            return;
        }
    }
    sceIoMkdir((DATA_DIR "/" + region).c_str(), 0777);
    sceIoMkdir(card.c_str(), 0777);
    if (present) {
        const std::string folder = DATA_DIR "/backup";
        sceIoMkdir(folder.c_str(), 0777);
        std::string old;
        for (int i = 1; old.empty() || exists(old); i++) old = folder + "/" + maker + "-" + game + "-" + kSaveName + "." + std::to_string(i) + ".gci";
        std::vector<uint8_t> data;
        if (!readFile(own, data) || !writeFile(old, data)) {
            log("saves: %s was not taken over, because the present save cannot be kept", save.path.c_str());
            return;
        }
        log("saves: the present save is now %s", old.c_str());
    }
    if (!writeFile(own, save.data)) {
        log("saves: %s could not be written", own.c_str());
        return;
    }
    log("saves: took over %s", save.path.c_str());
    if (wanted) {
        sceIoRemove((save.path + ".done").c_str());
        sceIoRename(save.path.c_str(), (save.path + ".done").c_str());  // Not again at the next start
    }
}
}  // namespace vita
