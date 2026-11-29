#pragma once
// DarkMissionLights.h
// Reads the level's own light table and per-cell light lists from the
// game's mission files (.mis inside the .kpf archives), so the hook can ask
// "does this lamp light the room cell this prop stands in?" instead of
// guessing from distance and baked lighting.
//
// The Dark Engine stores each mission as a tag file. Its world-rep chunk
// (WR, WRRGB or the NewDark WREXT) holds every room cell: the cell's
// bounding sphere and planes, its lightmaps, and the list of light-table
// indices the light baker found reaching that cell (ray-tested, so a lamp
// behind a wall is not in the list). After the cells come the BSP and the
// light table (position, direction, brightness, cone, radius per light).
//
// The exact byte layout of some cell records differs between versions, so
// the walker calibrates itself: it tries the plausible record sizes on the
// first cells and keeps the combination that walks the whole chunk with
// sane values, and it finds the light table by checking every candidate
// against the cells' light indices. Every step reports why it failed.
//
// Portable C++17: no Windows headers. The hook supplies the archive paths.

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace DarkMission
{
// ---------------------------------------------------------------------------
// Raw DEFLATE (RFC 1951), enough for zip entries.
// ---------------------------------------------------------------------------
class Inflater
{
public:
    // Table-driven: codes up to kFastBits long are decoded with one lookup,
    // longer ones bit by bit. Bits are read 64 at a time.
    static bool Run(const uint8_t* in, size_t inSize, std::vector<uint8_t>& out,
        size_t expected)
    {
        Inflater s(in, inSize);
        out.resize(expected ? expected : 1u << 20);
        s.out_ = &out;
        s.outPos_ = 0;
        bool last = false;
        while (!last)
        {
            last = s.Get(1) != 0;
            const uint32_t type = s.Get(2);
            bool ok = false;
            if (s.overrun_) return false;
            if (type == 0) ok = s.Stored();
            else if (type == 1) ok = s.Fixed();
            else if (type == 2) ok = s.Dynamic();
            if (!ok || s.overrun_) return false;
        }
        out.resize(s.outPos_);
        return expected == 0 || s.outPos_ == expected;
    }

private:
    static constexpr int kFastBits = 10;
    struct Huffman
    {
        uint16_t fast[1 << kFastBits];   // (length << 9) | symbol, 0 = slow
        uint16_t count[16];
        uint16_t symbol[320];
    };

    Inflater(const uint8_t* in, size_t size) : in_(in), size_(size) {}

    void Refill()
    {
        while (bitCount_ <= 56)
        {
            uint64_t byte = 0;
            if (pos_ < size_) byte = in_[pos_];
            else if (pos_ >= size_ + 8) { overrun_ = true; return; }
            ++pos_;
            bitBuf_ |= byte << bitCount_;
            bitCount_ += 8;
        }
    }
    uint32_t Get(int n)
    {
        if (n == 0) return 0;
        if (bitCount_ < n) Refill();
        const uint32_t v = static_cast<uint32_t>(bitBuf_ & ((1ull << n) - 1ull));
        bitBuf_ >>= n;
        bitCount_ -= n;
        return v;
    }
    static uint32_t Reverse(uint32_t code, int length)
    {
        uint32_t r = 0;
        for (int i = 0; i < length; ++i) { r = (r << 1) | (code & 1u); code >>= 1; }
        return r;
    }
    static bool Build(Huffman& h, const uint8_t* lengths, int n)
    {
        std::memset(h.count, 0, sizeof(h.count));
        std::memset(h.fast, 0, sizeof(h.fast));
        for (int i = 0; i < n; ++i) h.count[lengths[i]]++;
        h.count[0] = 0;
        int left = 1;
        for (int len = 1; len < 16; ++len)
        {
            left <<= 1;
            left -= h.count[len];
            if (left < 0) return false;
        }
        uint16_t offs[16]{};
        for (int len = 1; len < 15; ++len) offs[len + 1] = offs[len] + h.count[len];
        for (int i = 0; i < n; ++i)
            if (lengths[i]) h.symbol[offs[lengths[i]]++] = static_cast<uint16_t>(i);
        // Canonical codes, entered bit-reversed into the lookup table.
        uint32_t code = 0;
        uint16_t next[16]{};
        uint16_t bl[16]{};
        for (int len = 1; len < 16; ++len)
        {
            code = (code + bl[len - 1]) << 1;
            bl[len] = h.count[len];
            next[len] = static_cast<uint16_t>(code);
        }
        for (int i = 0; i < n; ++i)
        {
            const int len = lengths[i];
            if (!len) continue;
            const uint32_t c = next[len]++;
            if (len > kFastBits) continue;
            const uint32_t r = Reverse(c, len);
            for (uint32_t k = r; k < (1u << kFastBits); k += 1u << len)
                h.fast[k] = static_cast<uint16_t>((len << 9) | i);
        }
        return true;
    }
    bool Decode(const Huffman& h, int& sym)
    {
        if (bitCount_ < 16) Refill();
        const uint16_t f = h.fast[bitBuf_ & ((1u << kFastBits) - 1u)];
        if (f)
        {
            const int len = f >> 9;
            sym = f & 511;
            bitBuf_ >>= len;
            bitCount_ -= len;
            return true;
        }
        int code = 0, first = 0, index = 0;
        for (int len = 1; len < 16; ++len)
        {
            code |= static_cast<int>(Get(1));
            const int count = h.count[len];
            if (code - count < first) { sym = h.symbol[index + (code - first)]; return true; }
            index += count;
            first += count;
            first <<= 1;
            code <<= 1;
        }
        return false;
    }
    static constexpr size_t kMaxInflateBytes = 256u * 1024u * 1024u;
    bool Room(size_t n)
    {
        if (outPos_ > kMaxInflateBytes || n > kMaxInflateBytes - outPos_)
            return false;
        const size_t needed = outPos_ + n;
        if (needed <= out_->size()) return true;
        size_t size = (std::max<size_t>)(out_->size(), 1024u);
        while (size < needed)
            size = size <= kMaxInflateBytes / 2u ? size * 2u : kMaxInflateBytes;
        out_->resize(size);
        return true;
    }
    bool Stored()
    {
        // Back to the byte boundary: drop the partial byte, then return the
        // whole bytes already in the bit buffer to the input.
        const int drop = bitCount_ & 7;
        bitBuf_ >>= drop;
        bitCount_ -= drop;
        pos_ -= static_cast<size_t>(bitCount_ / 8);
        bitBuf_ = 0;
        bitCount_ = 0;
        if (pos_ + 4 > size_) return false;
        const uint32_t len = in_[pos_] | (in_[pos_ + 1] << 8);
        const uint32_t nlen = in_[pos_ + 2] | (in_[pos_ + 3] << 8);
        pos_ += 4;
        if ((len ^ 0xFFFFu) != nlen || pos_ + len > size_) return false;
        if (!Room(len)) return false;
        std::memcpy(out_->data() + outPos_, in_ + pos_, len);
        outPos_ += len;
        pos_ += len;
        return true;
    }
    bool Codes(const Huffman& lit, const Huffman& dist)
    {
        static const uint16_t lbase[29] = { 3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,
            31,35,43,51,59,67,83,99,115,131,163,195,227,258 };
        static const uint8_t lext[29] = { 0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,
            4,4,4,4,5,5,5,5,0 };
        static const uint16_t dbase[30] = { 1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,
            193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577 };
        static const uint8_t dext[30] = { 0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,
            9,9,10,10,11,11,12,12,13,13 };
        for (;;)
        {
            int sym;
            if (!Decode(lit, sym) || overrun_) return false;
            if (sym < 256)
            {
                if (outPos_ >= out_->size() && !Room(1)) return false;
                (*out_)[outPos_++] = static_cast<uint8_t>(sym);
                continue;
            }
            if (sym == 256) return true;
            sym -= 257;
            if (sym >= 29) return false;
            const size_t len = lbase[sym] + Get(lext[sym]);
            int ds;
            if (!Decode(dist, ds) || ds >= 30) return false;
            const size_t d = dbase[ds] + Get(dext[ds]);
            if (d > outPos_) return false;
            if (!Room(len)) return false;
            uint8_t* o = out_->data();
            size_t from = outPos_ - d;
            for (size_t i = 0; i < len; ++i) o[outPos_++] = o[from++];
        }
    }
    bool Fixed()
    {
        struct FixedTables
        {
            Huffman lit{}, dist{};
            FixedTables()
            {
                uint8_t l[288];
                int i = 0;
                for (; i < 144; ++i) l[i] = 8;
                for (; i < 256; ++i) l[i] = 9;
                for (; i < 280; ++i) l[i] = 7;
                for (; i < 288; ++i) l[i] = 8;
                Build(lit, l, 288);
                uint8_t d[30];
                std::memset(d, 5, sizeof(d));
                Build(dist, d, 30);
            }
        };
        static const FixedTables tables;
        return Codes(tables.lit, tables.dist);
    }
    bool Dynamic()
    {
        uint32_t hlit = Get(5), hdist = Get(5), hclen = Get(4);
        hlit += 257; hdist += 1; hclen += 4;
        if (hlit > 286 || hdist > 30) return false;
        static const uint8_t order[19] = { 16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15 };
        uint8_t lengths[320]{};
        for (uint32_t i = 0; i < hclen; ++i)
            lengths[order[i]] = static_cast<uint8_t>(Get(3));
        Huffman lencode;
        if (!Build(lencode, lengths, 19)) return false;
        std::memset(lengths, 0, sizeof(lengths));
        uint32_t index = 0;
        while (index < hlit + hdist)
        {
            int sym;
            if (!Decode(lencode, sym)) return false;
            if (sym < 16) { lengths[index++] = static_cast<uint8_t>(sym); continue; }
            uint8_t value = 0;
            uint32_t repeat = 0;
            if (sym == 16)
            {
                if (index == 0) return false;
                value = lengths[index - 1];
                repeat = 3 + Get(2);
            }
            else if (sym == 17) repeat = 3 + Get(3);
            else repeat = 11 + Get(7);
            if (index + repeat > hlit + hdist) return false;
            while (repeat--) lengths[index++] = value;
        }
        if (lengths[256] == 0) return false;
        Huffman lit, dist;
        if (!Build(lit, lengths, static_cast<int>(hlit))) return false;
        if (!Build(dist, lengths + hlit, static_cast<int>(hdist))) return false;
        return Codes(lit, dist);
    }

    const uint8_t* in_;
    size_t size_, pos_ = 0;
    uint64_t bitBuf_ = 0;
    int bitCount_ = 0;
    bool overrun_ = false;
    std::vector<uint8_t>* out_ = nullptr;
    size_t outPos_ = 0;
};

// ---------------------------------------------------------------------------
// Zip archive (.kpf): list entries, read one.
// ---------------------------------------------------------------------------
struct ZipEntry
{
    std::string name;
    uint64_t localOffset = 0;
    uint32_t compressedSize = 0, size = 0;
    uint16_t method = 0;
};

inline uint16_t U16(const uint8_t* p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }
inline uint32_t U32(const uint8_t* p)
{
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
        (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}
inline float F32(const uint8_t* p) { float f; std::memcpy(&f, p, 4); return f; }

#ifdef _WIN32
inline std::FILE* OpenRead(const std::wstring& path)
{
    std::FILE* f = nullptr;
    return _wfopen_s(&f, path.c_str(), L"rb") == 0 ? f : nullptr;
}
inline bool Seek(std::FILE* f, uint64_t at) { return _fseeki64(f, static_cast<__int64>(at), SEEK_SET) == 0; }
inline uint64_t FileSize(std::FILE* f)
{
    if (_fseeki64(f, 0, SEEK_END) != 0) return 0;
    const __int64 pos = _ftelli64(f);
    return pos > 0 ? static_cast<uint64_t>(pos) : 0;
}
using PathString = std::wstring;
#else
inline std::FILE* OpenRead(const std::string& path) { return std::fopen(path.c_str(), "rb"); }
inline bool Seek(std::FILE* f, uint64_t at) { return fseeko(f, static_cast<off_t>(at), SEEK_SET) == 0; }
inline uint64_t FileSize(std::FILE* f)
{
    if (fseeko(f, 0, SEEK_END) != 0) return 0;
    const off_t pos = ftello(f);
    return pos > 0 ? static_cast<uint64_t>(pos) : 0;
}
using PathString = std::string;
#endif

inline bool ZipList(const PathString& path, std::vector<ZipEntry>& entries,
    std::string& error)
{
    std::FILE* f = OpenRead(path);
    if (!f) { error = "cannot open"; return false; }
    const uint64_t size = FileSize(f);
    if (size < 22) { std::fclose(f); error = "not a zip"; return false; }
    const uint64_t tail = (std::min<uint64_t>)(size, 65557);
    std::vector<uint8_t> buf(static_cast<size_t>(tail));
    if (!Seek(f, size - tail) || std::fread(buf.data(), 1, buf.size(), f) != buf.size())
    { std::fclose(f); error = "cannot read tail"; return false; }
    int64_t eocd = -1;
    for (int64_t i = static_cast<int64_t>(buf.size()) - 22; i >= 0; --i)
        if (U32(&buf[static_cast<size_t>(i)]) == 0x06054b50u) { eocd = i; break; }
    if (eocd < 0) { std::fclose(f); error = "not a zip"; return false; }
    const uint8_t* e = &buf[static_cast<size_t>(eocd)];
    const uint32_t cdSize = U32(e + 12), cdOffset = U32(e + 16);
    if (cdOffset == 0xFFFFFFFFu || static_cast<uint64_t>(cdOffset) + cdSize > size)
    { std::fclose(f); error = "zip64 or bad directory"; return false; }
    std::vector<uint8_t> cd(cdSize);
    if (!Seek(f, cdOffset) || std::fread(cd.data(), 1, cd.size(), f) != cd.size())
    { std::fclose(f); error = "cannot read directory"; return false; }
    std::fclose(f);
    size_t p = 0;
    while (p + 46 <= cd.size() && U32(&cd[p]) == 0x02014b50u)
    {
        ZipEntry z;
        z.method = U16(&cd[p + 10]);
        z.compressedSize = U32(&cd[p + 20]);
        z.size = U32(&cd[p + 24]);
        const uint16_t n = U16(&cd[p + 28]), x = U16(&cd[p + 30]), c = U16(&cd[p + 32]);
        z.localOffset = U32(&cd[p + 42]);
        if (p + 46 + n > cd.size()) break;
        z.name.assign(reinterpret_cast<const char*>(&cd[p + 46]), n);
        entries.push_back(z);
        p += 46u + n + x + c;
    }
    return true;
}

inline bool ZipRead(const PathString& path, const ZipEntry& z,
    std::vector<uint8_t>& out, std::string& error)
{
    std::FILE* f = OpenRead(path);
    if (!f) { error = "cannot open"; return false; }
    uint8_t local[30];
    if (!Seek(f, z.localOffset) || std::fread(local, 1, 30, f) != 30 ||
        U32(local) != 0x04034b50u)
    { std::fclose(f); error = "bad local header"; return false; }
    const uint64_t data = z.localOffset + 30u + U16(local + 26) + U16(local + 28);
    std::vector<uint8_t> packed(z.compressedSize);
    if (!Seek(f, data) || std::fread(packed.data(), 1, packed.size(), f) != packed.size())
    { std::fclose(f); error = "short read"; return false; }
    std::fclose(f);
    if (z.method == 0) { out.swap(packed); return true; }
    if (z.method != 8) { error = "method " + std::to_string(z.method); return false; }
    if (!Inflater::Run(packed.data(), packed.size(), out, z.size))
    { error = "inflate failed"; return false; }
    return true;
}

// ---------------------------------------------------------------------------
// Decoded mission.
// ---------------------------------------------------------------------------
struct Light
{
    float position[3]{};
    float brightness = 0.0f;  // largest brightness field
    float radius = 0.0f;      // last field of the record; 0 = unlimited
    uint32_t floats = 0;      // record size / 4
    float raw[16]{};          // the record as floats, for the log
};

struct Cell
{
    float center[3]{};
    float radius = 0.0f;
    uint32_t planeStart = 0, lightStart = 0;
    uint16_t planeCount = 0, lightCount = 0;
    // The cell's animated lights (light-table indices, flickering or
    // switchable lamps) and how many of them its polygons use in all.
    uint32_t animStart = 0;
    uint16_t animCount = 0, animPolyUses = 0;
    // Its polygons (Mission::polys), for tracing rays through the level.
    uint32_t polyStart = 0;
    uint16_t polyCount = 0;
    // The cell's medium from its header: 1 = air, 2 = water (0 = solid).
    // Portals between an air and a water cell are the water's surface.
    uint8_t medium = 1;
    uint8_t flags = 0;
};

// One polygon of a cell: a wall, floor or ceiling the engine draws, or a
// portal into a neighbouring cell (or both: a water surface).
struct Poly
{
    uint32_t vertexStart = 0;   // into Mission::polyVertices (3 floats each)
    uint16_t vertexCount = 0;
    uint16_t plane = 0;         // into Mission::planes (global index)
    int32_t target = -1;        // portal: the cell on the other side
    bool render = false;        // drawn (has a texture and a light map)
    float light[3]{};           // its light map's average colour (0-1)
    // Drawn polygons: where its render record, light map info and static
    // light map sit in the mission file (0: none).
    uint32_t renderAt = 0, infoAt = 0, mapAt = 0;
    // Its static light map, when the mapping was worked out: the texel
    // coordinate of a point x on the polygon is (dot(x, mapU.xyz) + mapU.w,
    // dot(x, mapV.xyz) + mapV.w), texel centres at +0.5; the texels are
    // Mission::lightTexels[mapStart ...], mapW per row, mapH rows.
    bool mapped = false;
    uint8_t mapW = 0, mapH = 0;
    uint32_t mapStart = 0;
    float mapU[4]{}, mapV[4]{};
};

struct Mission
{
    std::string name;      // e.g. "medsci1.mis"
    std::string source;    // archive it came from
    std::string chunk;     // WR, WRRGB or WREXT
    std::string layout;    // the record sizes the walker settled on
    std::vector<Cell> cells;
    std::vector<float> planes;        // 4 per plane: normal, d
    std::vector<uint16_t> lightIndex; // per-cell lists, flattened
    std::vector<uint16_t> animIndex;  // per-cell animated lights, flattened
    std::vector<Light> lights;
    float insideSign = 1.0f;          // sign of dot(n,p)+d inside a cell
    // Level geometry for ray tracing: every cell's polygons with their
    // corners in order, portals with the cell beyond. Valid only when every
    // cell decoded (portal targets are cell numbers).
    std::vector<Poly> polys;
    std::vector<float> polyVertices;
    std::vector<uint32_t> lightTexels; // static light maps, 0xAARRGGBB-free RGB: R | G<<8 | B<<16
    uint32_t mappedPolys = 0, unmappedPolys = 0;  // 3 per corner, polygon by polygon
    bool geometry = false;
    uint32_t texelBytes = 0;          // light map texel size (1, 2 or 4)
    float boundsMin[3]{}, boundsMax[3]{};

    // Placed objects: number, where the level put it, and its model (an
    // index into models, or -1 for objects with none: markers, sounds).
    struct Object { int32_t id; float position[3]; int32_t model; };
    std::vector<Object> objects;
    std::vector<std::string> models;
    std::string gamFile;               // the game system it inherits from
    // Until resolved against the game system: models named on the objects
    // themselves, and MetaProp links (object -> archetype or metaproperty).
    struct Link { int32_t source, target; uint32_t priority; };
    std::vector<std::pair<int32_t, std::string>> ownModels;
    std::vector<Link> metaProps;

    // The object placed at p: within xy across and z up or down (objects
    // settle onto the floor, so height is allowed more). -1 when none.
    int FindObject(const float p[3], float xy = 0.35f, float z = 1.25f) const
    {
        int best = -1;
        float bestD2 = 1e30f;
        for (size_t i = 0; i < objects.size(); ++i)
        {
            const Object& o = objects[i];
            if (o.model < 0) continue;
            const float dx = o.position[0] - p[0], dy = o.position[1] - p[1],
                dz = o.position[2] - p[2];
            if (dx * dx + dy * dy > xy * xy || std::fabs(dz) > z) continue;
            const float d2 = dx * dx + dy * dy + dz * dz;
            if (d2 < bestD2) { bestD2 = d2; best = static_cast<int>(i); }
        }
        return best;
    }

    // The cell holding point p, or -1.
    int FindCell(const float p[3]) const
    {
        int best = -1;
        float bestSlack = -0.5f;  // accept points up to half a unit outside
        for (size_t i = 0; i < cells.size(); ++i)
        {
            const Cell& c = cells[i];
            float d2 = 0.0f;
            for (int a = 0; a < 3; ++a) { const float d = p[a] - c.center[a]; d2 += d * d; }
            if (d2 > (c.radius + 0.5f) * (c.radius + 0.5f)) continue;
            float slack = 1e30f;
            for (uint32_t k = 0; k < c.planeCount; ++k)
            {
                const float* pl = &planes[(c.planeStart + k) * 4u];
                const float s = insideSign * (pl[0] * p[0] + pl[1] * p[1] +
                    pl[2] * p[2] + pl[3]);
                if (s < slack) slack = s;
            }
            if (slack >= 0.0f) return static_cast<int>(i);
            if (slack > bestSlack) { bestSlack = slack; best = static_cast<int>(i); }
        }
        return best;
    }
    // The light-table entry at position p (within tolerance), or -1.
    int FindLight(const float p[3], float tolerance = 0.75f) const
    {
        int best = -1;
        float bestD2 = tolerance * tolerance;
        for (size_t i = 0; i < lights.size(); ++i)
        {
            float d2 = 0.0f;
            for (int a = 0; a < 3; ++a)
            { const float d = lights[i].position[a] - p[a]; d2 += d * d; }
            if (d2 < bestD2) { bestD2 = d2; best = static_cast<int>(i); }
        }
        return best;
    }
    bool CellHasLight(int cell, int light) const
    {
        if (cell < 0 || light < 0) return false;
        const Cell& c = cells[static_cast<size_t>(cell)];
        for (uint32_t k = 0; k < c.lightCount; ++k)
            if (lightIndex[c.lightStart + k] == light) return true;
        return false;
    }
};

// ---------------------------------------------------------------------------
// Tag file and world rep.
// ---------------------------------------------------------------------------
struct Chunk { std::string name; size_t offset = 0, size = 0; };

inline bool TagChunks(const std::vector<uint8_t>& f, std::vector<Chunk>& chunks,
    std::string& error)
{
    if (f.size() < 272) { error = "too small for a tag file"; return false; }
    const uint32_t inv = U32(&f[0]);
    if (U32(&f[268]) != 0xEFBEADDEu) error = "no DEADBEEF marker (continuing)";
    if (static_cast<uint64_t>(inv) + 4 > f.size()) { error = "bad table offset"; return false; }
    const uint32_t count = U32(&f[inv]);
    if (static_cast<uint64_t>(inv) + 4 + static_cast<uint64_t>(count) * 20 > f.size())
    { error = "bad table size"; return false; }
    for (uint32_t i = 0; i < count; ++i)
    {
        const uint8_t* e = &f[inv + 4 + i * 20];
        Chunk c;
        c.name.assign(reinterpret_cast<const char*>(e),
            strnlen(reinterpret_cast<const char*>(e), 12));
        const uint32_t off = U32(e + 12), size = U32(e + 16);
        // Each chunk starts with a 24-byte header (name, version, zero).
        if (static_cast<uint64_t>(off) + 24 + size <= f.size())
        { c.offset = off + 24u; c.size = size; }
        else if (size >= 24 && static_cast<uint64_t>(off) + size <= f.size())
        { c.offset = off + 24u; c.size = size - 24u; }
        else continue;
        chunks.push_back(c);
    }
    return true;
}

struct CellLayout
{
    uint32_t header = 31;      // cell header bytes; sphere in the last 16
    uint32_t renderPoly = 48;  // per textured polygon
    uint32_t lightInfo = 20;   // per textured polygon
    uint32_t sizeAt = 6;       // lightInfo: uint8 height, uint8 width
    uint32_t animAt = 16;      // lightInfo: uint32 animated-light mask
    uint32_t texel = 2;        // lightmap bytes per texel
    uint32_t indexBytes = 2;   // light index size
};

inline bool Finite(float v) { return std::isfinite(v) && std::fabs(v) < 1e6f; }

// Walks one cell from p. Fills cell/planes/lights when out != nullptr.
// Returns the offset after the cell, or 0 when the bytes do not fit.
inline size_t WalkCell(const uint8_t* d, size_t p, size_t end, const CellLayout& L,
    Mission* out, const char** why = nullptr)
{
    const char* dummy = nullptr;
    const char*& reason = why ? *why : dummy;
#define DM_FAIL(text) do { reason = text; return 0; } while (false)
    if (p + L.header > end) DM_FAIL("end of chunk");
    const uint8_t* h = d + p;
    const uint32_t nVerts = h[0], nPolys = h[1], nRender = h[2], nPlanes = h[4];
    const uint32_t nAnim = L.header == 31 ? h[13] : h[L.header - 18];
    const float* sphere = nullptr;
    float sp[4];
    for (int k = 0; k < 4; ++k) sp[k] = F32(h + L.header - 16 + k * 4);
    sphere = sp;
    if (!nVerts || !nPolys || nRender > nPolys || !nPlanes) DM_FAIL("header counts");
    for (int k = 0; k < 4; ++k) if (!Finite(sphere[k])) DM_FAIL("sphere");
    if (sphere[3] <= 0.0f) DM_FAIL("sphere radius");
    p += L.header;
    // Vertices, all within the bounding sphere.
    if (p + nVerts * 12 > end) DM_FAIL("end in vertices");
    for (uint32_t v = 0; v < nVerts; ++v)
    {
        float d2 = 0.0f;
        for (int a = 0; a < 3; ++a)
        {
            const float x = F32(d + p + v * 12 + a * 4);
            if (!Finite(x)) DM_FAIL("vertex value");
            d2 += (x - sphere[a]) * (x - sphere[a]);
        }
        if (d2 > (sphere[3] * 1.05f + 0.5f) * (sphere[3] * 1.05f + 0.5f))
            DM_FAIL("vertex outside sphere");
    }
    p += nVerts * 12;
    const size_t vertsAt = p - nVerts * 12;
    const uint32_t nPortals = h[3];
    // Polygons: 8 bytes, vertex count at byte 1, plane at byte 2.
    if (p + nPolys * 8 > end) DM_FAIL("end in polygons");
    const size_t polysAt = p;
    uint32_t polyVerts = 0;
    for (uint32_t k = 0; k < nPolys; ++k)
    {
        const uint8_t* poly = d + p + k * 8;
        if (poly[1] < 3 || poly[2] >= nPlanes) DM_FAIL("polygon");
        polyVerts += poly[1];
    }
    p += nPolys * 8;
    p += nRender * L.renderPoly;
    // Vertex index list: its count must equal the polygons' vertex total.
    if (p + 4 > end || U32(d + p) != polyVerts) DM_FAIL("index count");
    const size_t indexAt = p + 4;
    p += 4 + polyVerts;
    // Planes: unit normals.
    if (p + nPlanes * 16 > end) DM_FAIL("end in planes");
    for (uint32_t k = 0; k < nPlanes; ++k)
    {
        const float* n = reinterpret_cast<const float*>(d + p + k * 16);
        float nn[4];
        std::memcpy(nn, n, 16);
        const float len = nn[0] * nn[0] + nn[1] * nn[1] + nn[2] * nn[2];
        if (!Finite(nn[3]) || std::fabs(len - 1.0f) > 0.05f) DM_FAIL("plane normal");
    }
    const size_t planesAt = p;
    p += nPlanes * 16;
    const size_t animAt = p;
    p += nAnim * 2;
    // Light map info and the light maps themselves.
    if (p + nRender * L.lightInfo > end) DM_FAIL("end in light info");
    const size_t infoAt = p;
    uint64_t mapBytes = 0;
    uint32_t animUses = 0;
    for (uint32_t k = 0; k < nRender; ++k)
    {
        const uint8_t* li = d + p + k * L.lightInfo;
        const uint32_t hgt = li[L.sizeAt], wid = li[L.sizeAt + 1];
        uint32_t anim = U32(li + L.animAt), maps = 1;
        while (anim) { maps += anim & 1u; anim >>= 1; }
        animUses += maps - 1;
        mapBytes += static_cast<uint64_t>(hgt) * wid * L.texel * maps;
    }
    p += nRender * L.lightInfo;
    if (p + mapBytes + 4 > end) DM_FAIL("end in light maps");
    const size_t mapsAt = p;
    p += static_cast<size_t>(mapBytes);
    // The lights the baker found reaching this cell.
    const uint32_t nLights = U32(d + p);
    if (nLights > 4096 || p + 4 + static_cast<uint64_t>(nLights) * L.indexBytes > end)
        DM_FAIL("light list");
    p += 4;
    if (out)
    {
        Cell c;
        c.medium = h[5];
        c.flags = h[6];
        std::memcpy(c.center, sphere, 12);
        c.radius = sphere[3];
        c.planeStart = static_cast<uint32_t>(out->planes.size() / 4);
        c.planeCount = static_cast<uint16_t>(nPlanes);
        for (uint32_t k = 0; k < nPlanes * 4; ++k)
            out->planes.push_back(F32(d + planesAt + k * 4));
        c.animStart = static_cast<uint32_t>(out->animIndex.size());
        c.animCount = static_cast<uint16_t>(nAnim);
        c.animPolyUses = static_cast<uint16_t>((std::min<uint32_t>)(animUses, 65535u));
        for (uint32_t k = 0; k < nAnim; ++k)
            out->animIndex.push_back(U16(d + animAt + k * 2));
        // Polygons: corners from the index list, portal targets, and each
        // drawn polygon's average light map colour (its static map).
        c.polyStart = static_cast<uint32_t>(out->polys.size());
        c.polyCount = static_cast<uint16_t>(nPolys);
        size_t corner = indexAt;
        size_t map = mapsAt;
        for (uint32_t k = 0; k < nPolys; ++k)
        {
            const uint8_t* poly = d + polysAt + k * 8;
            Poly q;
            q.vertexCount = poly[1];
            q.plane = static_cast<uint16_t>(c.planeStart + poly[2]);
            q.vertexStart = static_cast<uint32_t>(out->polyVertices.size() / 3);
            for (uint32_t v = 0; v < poly[1]; ++v)
            {
                const uint32_t vi = d[corner + v];
                for (int a = 0; a < 3; ++a)
                    out->polyVertices.push_back(vi < nVerts ?
                        F32(d + vertsAt + vi * 12 + a * 4) : sphere[a]);
            }
            corner += poly[1];
            if (k >= nPolys - nPortals) q.target = U16(poly + 4);
            if (k < nRender)
            {
                q.render = true;
                q.renderAt = static_cast<uint32_t>(polysAt + nPolys * 8 + k * L.renderPoly);
                q.infoAt = static_cast<uint32_t>(infoAt + k * L.lightInfo);
                q.mapAt = static_cast<uint32_t>(map);
                const uint8_t* li = d + infoAt + k * L.lightInfo;
                const uint32_t hgt = li[L.sizeAt], wid = li[L.sizeAt + 1];
                uint32_t anim = U32(li + L.animAt), maps = 1;
                while (anim) { maps += anim & 1u; anim >>= 1; }
                const uint32_t texels = hgt * wid;
                double sum[3] = { 0.0, 0.0, 0.0 };
                for (uint32_t t = 0; t < texels; ++t)
                {
                    const uint8_t* x = d + map + t * L.texel;
                    float rgb[3];
                    if (L.texel == 4)
                    { rgb[0] = x[2] / 255.0f; rgb[1] = x[1] / 255.0f; rgb[2] = x[0] / 255.0f; }
                    else if (L.texel == 2)
                    {
                        const uint32_t v16 = U16(x);
                        rgb[0] = (v16 & 31u) / 31.0f;
                        rgb[1] = ((v16 >> 5) & 31u) / 31.0f;
                        rgb[2] = ((v16 >> 10) & 31u) / 31.0f;
                    }
                    else rgb[0] = rgb[1] = rgb[2] = x[0] / 255.0f;
                    for (int a = 0; a < 3; ++a) sum[a] += rgb[a];
                }
                if (texels)
                    for (int a = 0; a < 3; ++a)
                        q.light[a] = static_cast<float>(sum[a] / texels);
                // Where the map lies on the polygon. Its texel grid follows
                // the texture axes: texel = scale * (dot(x - anchor, axis) /
                // |axis|^2 + base), the map starting at the info's (u, v).
                // The scale is normally 4 but can differ per polygon, so it
                // is the one that makes the corners fit the map's size.
                if (texels && L.renderPoly >= 32)
                {
                    const uint8_t* r = d + q.renderAt;
                    float tu[3], tv[3];
                    for (int a = 0; a < 3; ++a) { tu[a] = F32(r + a * 4); tv[a] = F32(r + 12 + a * 4); }
                    const float uu = tu[0] * tu[0] + tu[1] * tu[1] + tu[2] * tu[2];
                    const float vv = tv[0] * tv[0] + tv[1] * tv[1] + tv[2] * tv[2];
                    const float uv = tu[0] * tv[0] + tu[1] * tv[1] + tu[2] * tv[2];
                    float ub, vb;
                    if (L.renderPoly >= 52) { ub = F32(r + 24); vb = F32(r + 28); }
                    else { ub = static_cast<int16_t>(U16(r + 24)) / 4096.0f; vb = static_cast<int16_t>(U16(r + 26)) / 4096.0f; }
                    const int lu = static_cast<int16_t>(U16(li)), lv = static_cast<int16_t>(U16(li + 2));
                    const float* anchor = &out->polyVertices[q.vertexStart * 3];
                    if (uu > 1e-8f && vv > 1e-8f && std::fabs(uv) <= 1e-3f * std::sqrt(uu * vv) &&
                        Finite(ub) && Finite(vb))
                    {
                        float tMin[2] = { 1e30f, 1e30f }, tMax[2] = { -1e30f, -1e30f };
                        for (uint32_t v = 0; v < q.vertexCount; ++v)
                        {
                            const float* x = &out->polyVertices[(q.vertexStart + v) * 3];
                            const float e[3] = { x[0] - anchor[0], x[1] - anchor[1], x[2] - anchor[2] };
                            const float a = (e[0] * tu[0] + e[1] * tu[1] + e[2] * tu[2]) / uu + ub;
                            const float b = (e[0] * tv[0] + e[1] * tv[1] + e[2] * tv[2]) / vv + vb;
                            tMin[0] = (std::min)(tMin[0], a); tMax[0] = (std::max)(tMax[0], a);
                            tMin[1] = (std::min)(tMin[1], b); tMax[1] = (std::max)(tMax[1], b);
                        }
                        static const float scales[] = { 4.0f, 2.0f, 8.0f, 1.0f, 16.0f, 0.5f };
                        for (float sc : scales)
                        {
                            const int u0 = static_cast<int>(std::floor(tMin[0] * sc + 1e-3f));
                            const int v0 = static_cast<int>(std::floor(tMin[1] * sc + 1e-3f));
                            const int uw = static_cast<int>(std::floor(tMax[0] * sc - 1e-3f)) - u0 + 1;
                            const int vh = static_cast<int>(std::floor(tMax[1] * sc - 1e-3f)) - v0 + 1;
                            if (std::abs(u0 - lu) > 1 || std::abs(v0 - lv) > 1 ||
                                uw > static_cast<int>(wid) || uw < static_cast<int>(wid) - 2 ||
                                vh > static_cast<int>(hgt) || vh < static_cast<int>(hgt) - 2) continue;
                            q.mapped = true;
                            q.mapW = static_cast<uint8_t>(wid);
                            q.mapH = static_cast<uint8_t>(hgt);
                            const float au = sc / uu, av = sc / vv;
                            for (int a = 0; a < 3; ++a) { q.mapU[a] = tu[a] * au; q.mapV[a] = tv[a] * av; }
                            q.mapU[3] = sc * ub - lu - (anchor[0] * q.mapU[0] + anchor[1] * q.mapU[1] + anchor[2] * q.mapU[2]);
                            q.mapV[3] = sc * vb - lv - (anchor[0] * q.mapV[0] + anchor[1] * q.mapV[1] + anchor[2] * q.mapV[2]);
                            break;
                        }
                    }
                    if (q.mapped)
                    {
                        q.mapStart = static_cast<uint32_t>(out->lightTexels.size());
                        for (uint32_t t = 0; t < texels; ++t)
                        {
                            const uint8_t* x = d + map + t * L.texel;
                            uint32_t rgb;
                            if (L.texel == 4) rgb = x[2] | (x[1] << 8) | (x[0] << 16);
                            else if (L.texel == 2)
                            {
                                const uint32_t v16 = U16(x);
                                rgb = ((v16 & 31u) * 255u / 31u) | ((((v16 >> 5) & 31u) * 255u / 31u) << 8) |
                                    ((((v16 >> 10) & 31u) * 255u / 31u) << 16);
                            }
                            else rgb = x[0] * 0x010101u;
                            out->lightTexels.push_back(rgb);
                        }
                        ++out->mappedPolys;
                    }
                    else ++out->unmappedPolys;
                }
                map += static_cast<size_t>(texels) * L.texel * maps;
            }
            out->polys.push_back(q);
        }
        c.lightStart = static_cast<uint32_t>(out->lightIndex.size());
        c.lightCount = static_cast<uint16_t>(nLights);
        for (uint32_t k = 0; k < nLights; ++k)
            out->lightIndex.push_back(static_cast<uint16_t>(L.indexBytes == 2 ?
                U16(d + p + k * 2) : U32(d + p + k * 4)));
        out->cells.push_back(c);
    }
    p += nLights * L.indexBytes;
    return p;
#undef DM_FAIL
}

// Plausible cell header looks (used to confirm a walk landed on a cell).
inline bool LooksLikeCell(const uint8_t* d, size_t p, size_t end, const CellLayout& L)
{
    if (p + L.header > end) return false;
    const uint8_t* h = d + p;
    if (!h[0] || !h[1] || h[2] > h[1] || !h[4]) return false;
    for (int k = 0; k < 4; ++k)
        if (!Finite(F32(h + L.header - 16 + k * 4))) return false;
    return F32(h + L.header - 4) > 0.0f;
}

// Cells walked: keep them, then find the light table after them.
inline bool FinishWorldRep(const uint8_t* d, size_t end, size_t p, uint32_t hb,
    const CellLayout& L, Mission& trial, uint32_t skipped, Mission& m,
    std::string& error)
{
    m.cells.swap(trial.cells);
    m.planes.swap(trial.planes);
    m.lightIndex.swap(trial.lightIndex);
    m.animIndex.swap(trial.animIndex);
    m.polys.swap(trial.polys);
    m.polyVertices.swap(trial.polyVertices);
    m.lightTexels.swap(trial.lightTexels);
    m.mappedPolys = trial.mappedPolys;
    m.unmappedPolys = trial.unmappedPolys;
    m.geometry = skipped == 0 && !m.polys.empty();
    m.texelBytes = L.texel;
    m.layout = "header=" + std::to_string(hb) + " cell=" + std::to_string(L.header) +
        " renderPoly=" + std::to_string(L.renderPoly) + " lightInfo=" +
        std::to_string(L.lightInfo) + " texel=" + std::to_string(L.texel) +
        " index=" + std::to_string(L.indexBytes);
    if (skipped) m.layout += " skippedCells=" + std::to_string(skipped);
    const size_t cellsEnd = p;

    // Bounds of the level.
    for (int a = 0; a < 3; ++a) { m.boundsMin[a] = 1e30f; m.boundsMax[a] = -1e30f; }
    for (const Cell& cell : m.cells)
        for (int a = 0; a < 3; ++a)
        {
            m.boundsMin[a] = (std::min)(m.boundsMin[a], cell.center[a] - cell.radius);
            m.boundsMax[a] = (std::max)(m.boundsMax[a], cell.center[a] + cell.radius);
        }
    uint32_t maxIndex = 0;
    for (uint16_t li2 : m.lightIndex) maxIndex = (std::max<uint32_t>)(maxIndex, li2);

    // Which side of a cell's planes is inside: the side its centre is on.
    int positive = 0, negative = 0;
    for (size_t ci = 0; ci < m.cells.size(); ci += 1 + m.cells.size() / 512)
    {
        const Cell& cell = m.cells[ci];
        for (uint32_t k = 0; k < cell.planeCount; ++k)
        {
            const float* pl = &m.planes[(cell.planeStart + k) * 4u];
            const float s = pl[0] * cell.center[0] + pl[1] * cell.center[1] +
                pl[2] * cell.center[2] + pl[3];
            (s >= 0.0f ? positive : negative)++;
        }
    }
    m.insideSign = positive >= negative ? 1.0f : -1.0f;

    // The light table: a count (or two) followed by records whose
    // (the data before it need not be a multiple of 4 bytes, so every
    // byte offset is tried)
    // positions are all inside the level, with more entries than
    // the largest index any cell uses.
    static const uint32_t recordSizes[] = { 48, 40, 44, 52, 56, 60, 64 };
    uint64_t nearestGood = 0;
    std::string nearest;
    // Scores a table starting at offset o: the best record size and count
    // form there, or bestForm = -1.
    auto evaluate = [&](size_t o, float& bestScore, int& bestForm, uint32_t& bestSize)
    {
        bestScore = 0.0f;
        bestForm = -1;
        bestSize = 0;
        for (int form = 0; form < 2; ++form)
        {
            const uint64_t n = form == 0 ? U32(d + o) :
                static_cast<uint64_t>(U32(d + o)) + U32(d + o + 4);
            const size_t start = o + (form == 0 ? 4 : 8);
            if (n <= maxIndex || n > 4096 || n < 2) continue;
            for (uint32_t rs : recordSizes)
            {
                if (start + n * rs > end) continue;
                // Cheap first test: most of the first records must look like
                // lamps (real position inside the level, real colour). Nearly
                // every offset fails here, before the full scan below. Not
                // all of them: a table can start with a parked lamp.
                {
                    uint32_t good = 0, tested = 0;
                    for (uint64_t i = 0; i < n && i < 6; ++i)
                    {
                        const uint8_t* r = d + start + i * rs;
                        bool ok = true;
                        for (uint32_t k = 0; k < 9 && ok; ++k)
                        {
                            if (k >= 3 && k < 6) continue;
                            const float v = F32(r + k * 4);
                            if (!Finite(v) || (v != 0.0f && std::fabs(v) < 1e-30f))
                                ok = false;
                            else if (k < 3 && (v < m.boundsMin[k] - 16.0f ||
                                v > m.boundsMax[k] + 16.0f)) ok = false;
                        }
                        ++tested;
                        good += ok;
                    }
                    if (good * 2 < tested) continue;
                }
                // Unused slots may hold anything; allow a few.
                uint64_t inside = 0, bad = 0, empty = 0, sampled = 0;
                for (uint64_t i = 0; i < n && bad * 10 <= n; ++i)
                {
                    const uint8_t* r = d + start + i * rs;
                    // Only position and colour must be real numbers:
                    // other fields can hold integers or flags.
                    bool good = true;
                    for (uint32_t k = 0; k < 9 && good; ++k)
                    {
                        if (k >= 3 && k < 6) continue;  // direction
                        const float v = F32(r + k * 4);
                        // Denormals are integers or flags read as floats.
                        if (!Finite(v) || (v != 0.0f && std::fabs(v) < 1e-30f))
                            good = false;
                    }
                    float pos[3];
                    for (int a = 0; a < 3 && good; ++a)
                    {
                        pos[a] = F32(r + a * 4);
                        if (pos[a] < m.boundsMin[a] - 16.0f ||
                            pos[a] > m.boundsMax[a] + 16.0f) good = false;
                    }
                    if (!good) { ++bad; continue; }
                    if (pos[0] == 0.0f && pos[1] == 0.0f && pos[2] == 0.0f) ++empty;
                    // Room lookups are costly: a sample is enough.
                    else if (sampled < 64) { ++sampled; if (m.FindCell(pos) >= 0) ++inside; }
                }
                if (bad * 10 > n || empty * 2 > n)
                {
                    if (n - bad > nearestGood)
                    {
                        nearestGood = n - bad;
                        char why[160];
                        std::snprintf(why, sizeof(why), " nearest table: +%zu n=%llu"
                            " record=%u bad=%llu empty=%llu", o - cellsEnd,
                            static_cast<unsigned long long>(n), rs,
                            static_cast<unsigned long long>(bad),
                            static_cast<unsigned long long>(empty));
                        nearest = why;
                    }
                    continue;
                }
                // Lights a cell lists must be near that cell.
                uint64_t pairs = 0, closeBy = 0;
                for (const Cell& cell : m.cells)
                    for (uint32_t k = 0; k < cell.lightCount; ++k)
                    {
                        const uint8_t* r = d + start +
                            static_cast<size_t>(m.lightIndex[cell.lightStart + k]) * rs;
                        float d2 = 0.0f;
                        for (int a = 0; a < 3; ++a)
                        {
                            const float x = F32(r + a * 4) - cell.center[a];
                            d2 += x * x;
                        }
                        const float reach = cell.radius + 80.0f;
                        ++pairs;
                        if (std::isfinite(d2) && d2 <= reach * reach) ++closeBy;
                    }
                const float inCells = sampled ? static_cast<float>(inside) / sampled : 0.0f;
                const float nearby = pairs ? static_cast<float>(closeBy) / pairs : 0.0f;
                if (inCells < 0.6f || nearby < 0.6f)
                {
                    if (n - bad > nearestGood)
                    {
                        nearestGood = n - bad;
                        char why[160];
                        std::snprintf(why, sizeof(why), " nearest table: +%zu n=%llu"
                            " record=%u inCells=%.2f nearby=%.2f", o - cellsEnd,
                            static_cast<unsigned long long>(n), rs, inCells, nearby);
                        nearest = why;
                    }
                    continue;
                }
                // Every table checked so far (original and SCP) uses 48-byte
                // records; in a small level another size can score as well by
                // chance, so 48 gets a small lead.
                const float score = inCells + nearby + (rs == 48 ? 0.15f : 0.0f);
                if (score > bestScore) { bestScore = score; bestForm = form; bestSize = rs; }
            }
        }
    };
    for (size_t first = cellsEnd; first + 8 <= end; ++first)
    {
        float bestScore;
        int bestForm;
        uint32_t bestSize;
        evaluate(first, bestScore, bestForm, bestSize);
        if (bestForm < 0) continue;
        // The first offset that passes can be a few bytes off the real
        // table (a count read across the previous field): keep the best
        // of the next few.
        size_t o = first;
        for (size_t q = first + 1; q <= first + 12 && q + 8 <= end; ++q)
        {
            float score;
            int form;
            uint32_t size;
            evaluate(q, score, form, size);
            if (form >= 0 && score > bestScore + 0.01f)
            { bestScore = score; bestForm = form; bestSize = size; o = q; }
        }
        const uint64_t n = bestForm == 0 ? U32(d + o) :
            static_cast<uint64_t>(U32(d + o)) + U32(d + o + 4);
        const size_t start = o + (bestForm == 0 ? 4 : 8);
        for (uint64_t i = 0; i < n; ++i)
        {
            const uint8_t* r = d + start + i * bestSize;
            Light l;
            l.floats = bestSize / 4;
            for (uint32_t k = 0; k < l.floats && k < 16; ++k)
                l.raw[k] = F32(r + k * 4);
            std::memcpy(l.position, l.raw, 12);
            // pos(3) dir(3) brightness(1 or 3) inner outer radius
            const uint32_t brightFields = l.floats >= 12 ? 3 : 1;
            for (uint32_t k = 0; k < brightFields; ++k)
                l.brightness = (std::max)(l.brightness, l.raw[6 + k]);
            l.radius = l.raw[(std::min<uint32_t>)(l.floats, 16) - 1];
            m.lights.push_back(l);
        }
        char extra[96];
        std::snprintf(extra, sizeof(extra),
            " lights@+%zu form=%d record=%u score=%.2f",
            o - cellsEnd, bestForm, bestSize, bestScore);
        m.layout += extra;
        return true;
    }
    error += (error.empty() ? "" : " ") + std::string("cells decoded (") + m.layout + ") but no light table found "
        "after them (largest cell light index " + std::to_string(maxIndex) + ")" +
        nearest;
    return true;  // cells are still useful
}

inline bool ParseWorldRep(const std::vector<uint8_t>& f, const Chunk& chunk,
    Mission& m, std::string& error)
{
    const uint8_t* d = f.data();
    const size_t begin = chunk.offset, end = chunk.offset + chunk.size;
    // The chunk header ends with the cell count (WR/WRRGB: data size, count;
    // WREXT has a few more fields first). Try each header length.
    static const uint32_t headers[] = { 8, 28, 32, 24, 20, 16, 12 };
    static const uint32_t cellHeaders[] = { 31, 32, 35, 39, 43 };
    static const uint32_t renderPolys[] = { 48, 52, 56, 60, 44, 64 };
    struct InfoLook { uint32_t size, sizeAt, animAt; };
    static const InfoLook infos[] = { {20,6,16}, {24,10,20}, {24,6,20}, {28,10,24} };
    static const uint32_t texels[] = { 2, 1, 4 };
    static const uint32_t indexSizes[] = { 2, 4 };
    std::string tried;
    uint32_t partialCells = 0, partialHeader = 0;
    CellLayout partial{};
    for (uint32_t hb : headers)
    {
        if (begin + hb > end) continue;
        const uint32_t nCells = U32(d + begin + hb - 4);
        if (!nCells || nCells > 65535) continue;
        for (uint32_t ch : cellHeaders)
        for (uint32_t rp : renderPolys)
        for (const InfoLook& li : infos)
        for (uint32_t tx : texels)
        for (uint32_t ix : indexSizes)
        {
            CellLayout L{ ch, rp, li.size, li.sizeAt, li.animAt, tx, ix };
            // Calibrate on the first few cells: each must end where a
            // plausible next cell begins.
            size_t p = begin + hb;
            bool ok = true;
            const uint32_t probe = (std::min<uint32_t>)(nCells, 8);
            for (uint32_t c = 0; c < probe && ok; ++c)
            {
                const size_t next = WalkCell(d, p, end, L, nullptr);
                if (!next || (c + 1 < nCells && !LooksLikeCell(d, next, end, L))) ok = false;
                p = next;
            }
            if (!ok) continue;
            // Walk everything with this layout.
            Mission trial;
            p = begin + hb;
            uint32_t c = 0;
            const char* why = nullptr;
            for (; c < nCells; ++c)
            {
                const size_t next = WalkCell(d, p, end, L, &trial, &why);
                if (!next) break;
                p = next;
            }
            if (c < nCells)
            {
                tried += " layout(" + std::to_string(ch) + "," + std::to_string(rp) +
                    "," + std::to_string(li.size) + "," + std::to_string(tx) +
                    ") stopped at cell " + std::to_string(c) + "/" +
                    std::to_string(nCells) + " (" + (why ? why : "?") + ");";
                if (c > partialCells)
                { partialCells = c; partial = L; partialHeader = hb; }
                continue;
            }
            return FinishWorldRep(d, end, p, hb, L, trial, 0, m, error);
        }
    }
    // No layout walked every cell: take the one that went furthest and
    // step over cells it cannot read (their lights are simply unknown).
    if (partialCells > 0)
    {
        Mission trial;
        size_t p = begin + partialHeader;
        const uint32_t nCells = U32(d + begin + partialHeader - 4);
        uint32_t skipped = 0;
        for (uint32_t c = 0; c < nCells && p; ++c)
        {
            size_t next = WalkCell(d, p, end, partial, &trial);
            if (!next)
            {
                // Find the next offset where two whole cells read cleanly.
                const size_t limit = (std::min)(end, p + (1u << 20));
                size_t q = p + 1;
                for (; q < limit; ++q)
                {
                    if (!LooksLikeCell(d, q, end, partial)) continue;
                    const size_t after = WalkCell(d, q, end, partial, nullptr);
                    if (!after) continue;
                    if (c + 1 < nCells && !LooksLikeCell(d, after, end, partial)) continue;
                    break;
                }
                if (q >= limit) break;
                ++skipped;
                next = WalkCell(d, q, end, partial, &trial);
            }
            p = next;
        }
        if (p && !trial.cells.empty())
        {
            error = "skipped " + std::to_string(skipped) + " unreadable cells;" + tried;
            return FinishWorldRep(d, end, p, partialHeader, partial, trial, skipped, m, error);
        }
    }
    error = "no cell layout fits:" + (tried.empty() ? std::string(" none passed the first cells") : tried);
    return false;
}
// Property chunks (P$...): records of { int32 object, uint32 size, data }.
template<class Visit>
inline void ForEachProperty(const std::vector<uint8_t>& f,
    const std::vector<Chunk>& chunks, const char* name, Visit visit)
{
    for (const Chunk& c : chunks)
    {
        if (c.name != name) continue;
        size_t p = c.offset;
        const size_t end = c.offset + c.size;
        while (p + 8 <= end)
        {
            const int32_t id = static_cast<int32_t>(U32(&f[p]));
            const uint32_t size = U32(&f[p + 4]);
            if (p + 8 + static_cast<uint64_t>(size) > end) break;
            visit(id, &f[p + 8], size);
            p += 8u + size;
        }
    }
}

// MetaProp links (L$MetaProp: 14-byte { id, source, target, flavor }) and
// their priorities (LD$MetaProp: uint32 data size, then { id, data }).
inline void ReadMetaProps(const std::vector<uint8_t>& f,
    const std::vector<Chunk>& chunks, std::vector<Mission::Link>& out)
{
    std::vector<std::pair<uint32_t, uint32_t>> priority;  // link id, priority
    for (const Chunk& c : chunks)
    {
        if (c.name != "LD$MetaProp" || c.size < 4) continue;
        const uint32_t dataSize = U32(&f[c.offset]);
        if (dataSize < 4 || dataSize > 64) continue;
        for (size_t p = c.offset + 4; p + 4 + dataSize <= c.offset + c.size;
             p += 4 + dataSize)
            priority.emplace_back(U32(&f[p]), U32(&f[p + 4]));
    }
    std::sort(priority.begin(), priority.end());
    for (const Chunk& c : chunks)
    {
        if (c.name != "L$MetaProp") continue;
        for (size_t p = c.offset; p + 14 <= c.offset + c.size; p += 14)
        {
            const uint32_t id = U32(&f[p]);
            Mission::Link link{ static_cast<int32_t>(U32(&f[p + 4])),
                static_cast<int32_t>(U32(&f[p + 8])), 0 };
            auto it = std::lower_bound(priority.begin(), priority.end(),
                std::make_pair(id, 0u));
            if (it != priority.end() && it->first == id) link.priority = it->second;
            out.push_back(link);
        }
    }
}

inline std::string PropertyText(const uint8_t* data, uint32_t size)
{
    return std::string(reinterpret_cast<const char*>(data),
        strnlen(reinterpret_cast<const char*>(data), size));
}

// The mission's own object data (positions, models, links), to resolve
// against the game system once that is read.
inline void ParseObjects(const std::vector<uint8_t>& f,
    const std::vector<Chunk>& chunks, Mission& m)
{
    for (const Chunk& c : chunks)
        if (c.name == "GAM_FILE" && c.size)
            m.gamFile = PropertyText(&f[c.offset], static_cast<uint32_t>(c.size));
    ForEachProperty(f, chunks, "P$Position",
        [&](int32_t id, const uint8_t* data, uint32_t size)
        {
            if (size < 12 || id <= 0) return;
            Mission::Object o{ id, { F32(data), F32(data + 4), F32(data + 8) }, -1 };
            if (Finite(o.position[0]) && Finite(o.position[1]) && Finite(o.position[2]))
                m.objects.push_back(o);
        });
    ForEachProperty(f, chunks, "P$ModelName",
        [&](int32_t id, const uint8_t* data, uint32_t size)
        { m.ownModels.emplace_back(id, PropertyText(data, size)); });
    ReadMetaProps(f, chunks, m.metaProps);
}

// The game system (.gam): archetype models and the archetype tree.
struct GameSystem
{
    std::string name;
    std::vector<std::pair<int32_t, std::string>> models;
    std::vector<Mission::Link> metaProps;
};
inline bool ParseGameSystem(const std::vector<uint8_t>& file, GameSystem& g,
    std::string& error)
{
    std::vector<Chunk> chunks;
    if (!TagChunks(file, chunks, error)) return false;
    ForEachProperty(file, chunks, "P$ModelName",
        [&](int32_t id, const uint8_t* data, uint32_t size)
        { g.models.emplace_back(id, PropertyText(data, size)); });
    ReadMetaProps(file, chunks, g.metaProps);
    return !g.models.empty();
}

// Gives every placed object its model: its own, or the first one found up
// its MetaProp links (lowest priority first: the archetype it was made
// from before any metaproperty added to it). Frees the pending data.
inline void ResolveObjects(Mission& m, const GameSystem* g)
{
    std::vector<std::pair<int32_t, std::string>> named = m.ownModels;
    std::vector<Mission::Link> links = m.metaProps;
    if (g)
    {
        named.insert(named.end(), g->models.begin(), g->models.end());
        links.insert(links.end(), g->metaProps.begin(), g->metaProps.end());
    }
    // Mission entries first, so they win over the game system's.
    std::stable_sort(named.begin(), named.end(),
        [](const auto& a, const auto& b) { return a.first < b.first; });
    std::sort(links.begin(), links.end(), [](const Mission::Link& a,
        const Mission::Link& b)
        { return a.source != b.source ? a.source < b.source : a.priority < b.priority; });
    auto modelOf = [&](int32_t id) -> const std::string* {
        auto it = std::lower_bound(named.begin(), named.end(), id,
            [](const auto& e, int32_t v) { return e.first < v; });
        return it != named.end() && it->first == id && !it->second.empty() ?
            &it->second : nullptr;
    };
    // Depth-first up the links (bounded: the tree is shallow).
    std::vector<std::pair<int32_t, int>> stack;
    for (Mission::Object& o : m.objects)
    {
        const std::string* found = nullptr;
        stack.assign(1, { o.id, 0 });
        while (!stack.empty() && !found)
        {
            const int32_t id = stack.back().first;
            const int depth = stack.back().second;
            stack.pop_back();
            if ((found = modelOf(id)) != nullptr) break;
            if (depth >= 24) continue;
            auto it = std::lower_bound(links.begin(), links.end(), id,
                [](const Mission::Link& l, int32_t v) { return l.source < v; });
            std::vector<int32_t> next;
            for (; it != links.end() && it->source == id; ++it) next.push_back(it->target);
            // Push in reverse so the lowest priority is visited first.
            for (auto r = next.rbegin(); r != next.rend(); ++r) stack.push_back(std::make_pair(*r, depth + 1));
        }
        if (!found) continue;
        auto existing = std::find(m.models.begin(), m.models.end(), *found);
        o.model = static_cast<int32_t>(existing - m.models.begin());
        if (existing == m.models.end()) m.models.push_back(*found);
    }
    m.ownModels.clear(); m.ownModels.shrink_to_fit();
    m.metaProps.clear(); m.metaProps.shrink_to_fit();
}

inline bool ParseMission(const std::vector<uint8_t>& file, Mission& m,
    std::string& error)
{
    std::vector<Chunk> chunks;
    if (!TagChunks(file, chunks, error)) return false;
    ParseObjects(file, chunks, m);
    std::string names;
    for (const char* want : { "WREXT", "WRRGB", "WR" })
        for (const Chunk& c : chunks)
            if (c.name == want)
            {
                m.chunk = c.name;
                return ParseWorldRep(file, c, m, error);
            }
    for (const Chunk& c : chunks) names += c.name + " ";
    error = "no WR chunk; chunks: " + names;
    return false;
}

inline bool EndsWithNoCase(const std::string& s, const char* suffix)
{
    const size_t n = std::strlen(suffix);
    if (s.size() < n) return false;
    for (size_t i = 0; i < n; ++i)
        if (std::tolower(static_cast<unsigned char>(s[s.size() - n + i])) !=
            std::tolower(static_cast<unsigned char>(suffix[i]))) return false;
    return true;
}
} // namespace DarkMission
