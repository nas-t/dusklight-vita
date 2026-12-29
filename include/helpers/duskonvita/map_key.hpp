#pragma once
// The minimap's key (from DuskOnVita, patch 0090, MIT).
//
// The minimap's pass draws, every painted frame, the outline and the rooms of the map (its path:
// up to a few hundred polygons and lines), then the doors, icons and cursors over it. The path only
// depends on a few values: this class holds those values for the last path the GX worker kept
// (mapPicture in draw_gl.cpp), and says whether the path about to be drawn is the same one.
//
// The key is the values themselves, not a hash of them: two different paths never look alike.
// Game thread only, no allocation (the game's heaps come and go with the areas), no SDK or game types.
#include <cstdint>
#include <cstring>

namespace twv::vita {
// What a word of the key describes, and so why a path had to be drawn again. Also the numbers that
// twv_vita_minimap_path passes to add().
enum MapKeyPart : uint8_t {
    MapKeyData,     // the rooms' map data was loaded, replaced or dropped
    MapKeyView,     // centre, scale, size, floor, mirror, outline and line widths
    MapKeyRooms,    // the rooms drawn, and each one's colours and line widths (here, visited, not)
    MapKeySwitches, // a part of a room that a game switch shows or hides
    MapKeyPartCount
};
// Why a path was sent again; the first four are MapKeyPart.
enum MapMiss : uint8_t {
    MapMissFirst = MapKeyPartCount, // no kept path yet
    MapMissLost,                    // the GX worker did not have it any more
    MapMissSize,                    // more values than the key holds: sent, not kept
    MapMissCount
};
constexpr const char* MapMissNames[MapMissCount] = {"data", "view", "rooms", "switches", "first", "lost", "size"};

class MapKey {
public:
    static constexpr unsigned MaxWords = 1024;

    void begin() noexcept {
        count_ = 0;
        overflow_ = false;
    }
    void add(unsigned part, uint32_t word) noexcept {
        if (count_ == MaxWords || part >= MapKeyPartCount) {
            overflow_ = true;
            return;
        }
        Side& s = sides_[current_];
        s.words[count_] = word;
        s.parts[count_++] = uint8_t(part);
    }
    struct Answer {
        bool same = false;            // the kept path is this one
        uint32_t id = 0;              // the kept path's number; 0: do not keep this one
        MapMiss miss = MapMissFirst;  // when not the same
    };
    // `lost`: the GX worker reported that the kept path is gone.
    Answer end(bool lost) noexcept {
        Answer a;
        if (overflow_) {
            valid_ = false;
            a.miss = MapMissSize;
            return a;
        }
        Side& s = sides_[current_];
        const Side& kept = sides_[current_ ^ 1u];
        if (!valid_) a.miss = MapMissFirst;
        else if (lost) a.miss = MapMissLost;
        else {
            const unsigned both = count_ < keptCount_ ? count_ : keptCount_;
            unsigned i = 0;
            while (i < both && s.words[i] == kept.words[i] && s.parts[i] == kept.parts[i]) ++i;
            if (i == count_ && i == keptCount_) {
                a.same = true;
                a.id = id_;
                return a;
            }
            a.miss = MapMiss(i < count_ ? s.parts[i] : kept.parts[i]);
        }
        // This key becomes the kept one, under a new number (never 0).
        if (++id_ == 0) id_ = 1;
        keptCount_ = count_;
        valid_ = true;
        current_ ^= 1u;
        a.id = id_;
        return a;
    }

private:
    struct Side {
        uint32_t words[MaxWords];
        uint8_t parts[MaxWords];
    };
    Side sides_[2] = {};
    unsigned current_ = 0, count_ = 0, keptCount_ = 0;
    uint32_t id_ = 0;
    bool overflow_ = false, valid_ = false;
};

}  // namespace twv::vita
