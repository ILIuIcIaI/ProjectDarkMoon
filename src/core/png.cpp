// A small PNG writer for screenshots and texture dumps, with its own deflate, so it needs no compression library.
// Each row gets the PNG filter that suits it best; the rows are then compressed with LZ77 (hash chains over the 32 KB
// window, one step of lazy matching) and Huffman codes made for each block. The match search is kept short, because
// the UI thread waits for screenshots.
#include <algorithm>
#include <array>
#include <bit>
#include <cstdlib>
#include <string>
#include <vector>

#include "core/png.h"

namespace {

// CRC-32 of the chunks. The table is made by the compiler, so threads writing pictures at the same time share nothing
// that changes.
constexpr std::array<u32, 256> makeCrcTable() {
    std::array<u32, 256> t{};
    for (u32 i = 0; i < 256; i++) {
        u32 c = i;
        for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        t[i] = c;
    }
    return t;
}
constexpr std::array<u32, 256> kCrcTable = makeCrcTable();

u32 crc32(const u8* p, size_t n, u32 crc = 0) {
    crc = ~crc;
    for (size_t i = 0; i < n; i++) crc = kCrcTable[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

// Adler-32 of the image data, which ends the zlib stream.
u32 adler32(const u8* p, size_t n) {
    u32 a = 1, b = 0;
    while (n > 0) {
        // 5552 bytes are the most that can be added up before b could pass 32 bits.
        const size_t k = std::min<size_t>(n, 5552);
        for (size_t i = 0; i < k; i++) a += p[i], b += a;
        a %= 65521, b %= 65521;
        p += k, n -= k;
    }
    return (b << 16) | a;
}

void be32(std::vector<u8>& v, u32 x) {
    for (int i = 3; i >= 0; i--) v.push_back(u8(x >> (8 * i)));
}

void chunk(std::vector<u8>& out, const char* type, const u8* data, size_t size) {
    be32(out, u32(size));
    const size_t start = out.size();
    out.insert(out.end(), type, type + 4);
    out.insert(out.end(), data, data + size);
    be32(out, crc32(out.data() + start, out.size() - start));
}

// How far a filtered byte is from zero when read as signed, which the filter choice keeps small.
inline u32 cost(int v) {
    const int s = s8(u8(v));
    return u32(s < 0 ? -s : s);
}

inline int paeth(int a, int b, int c) {
    const int pa = std::abs(b - c), pb = std::abs(a - c), pc = std::abs(a + b - 2 * c);
    return (pa <= pb && pa <= pc) ? a : (pb <= pc ? b : c);
}

// Writes each row as its filter type and the filtered bytes. A row gets the filter (None, Sub, Up, Average or Paeth)
// whose bytes, read as signed numbers, add up to the least: the usual choice, as small numbers compress best.
void filterRows(const u32* rgba, int w, int h, int bpp, u8* out) {
    const size_t n = size_t(w) * size_t(bpp);
    // The row and the one above, each after one pixel of zeros: PNG takes the pixel left of the first one, and the row
    // above the first row, as zero.
    std::vector<u8> rows(2 * (n + size_t(bpp)), 0);
    u8* prior = rows.data() + bpp;
    u8* cur = prior + n + bpp;
    for (int y = 0; y < h; y++) {
        const u32* src = rgba + size_t(y) * size_t(w);
        if (bpp == 3)
            for (size_t x = 0; x < size_t(w); x++) {
                const u32 p = src[x];
                cur[3 * x] = u8(p), cur[3 * x + 1] = u8(p >> 8), cur[3 * x + 2] = u8(p >> 16);
            }
        else
            for (size_t x = 0; x < size_t(w); x++) {
                const u32 p = src[x];
                cur[4 * x] = u8(p), cur[4 * x + 1] = u8(p >> 8), cur[4 * x + 2] = u8(p >> 16), cur[4 * x + 3] = u8(p >> 24);
            }
        const u8* left = cur - bpp;
        const u8* upLeft = prior - bpp;
        // One simple loop per filter, which the compiler can vectorise.
        u32 none = 0, sub = 0, up = 0, average = 0, predicted = 0;
        for (size_t i = 0; i < n; i++) none += cost(cur[i]);
        for (size_t i = 0; i < n; i++) sub += cost(cur[i] - left[i]);
        for (size_t i = 0; i < n; i++) up += cost(cur[i] - prior[i]);
        for (size_t i = 0; i < n; i++) average += cost(cur[i] - ((left[i] + prior[i]) >> 1));
        for (size_t i = 0; i < n; i++) predicted += cost(cur[i] - paeth(left[i], prior[i], upLeft[i]));
        const u32 sums[5] = {none, sub, up, average, predicted};
        int best = 0;
        for (int f = 1; f < 5; f++)
            if (sums[f] < sums[best]) best = f;
        u8* o = out + size_t(y) * (n + 1);
        *o++ = u8(best);
        switch (best) {
            case 0: memcpy(o, cur, n); break;
            case 1: for (size_t i = 0; i < n; i++) o[i] = u8(cur[i] - left[i]); break;
            case 2: for (size_t i = 0; i < n; i++) o[i] = u8(cur[i] - prior[i]); break;
            case 3: for (size_t i = 0; i < n; i++) o[i] = u8(cur[i] - ((left[i] + prior[i]) >> 1)); break;
            default: for (size_t i = 0; i < n; i++) o[i] = u8(cur[i] - paeth(left[i], prior[i], upLeft[i])); break;
        }
        std::swap(cur, prior);
    }
}

constexpr int kWindow = 1 << 15;  // matches reach back less than 32 KB
constexpr int kHashBits = 16;
constexpr int kMinMatch = 4;      // in filtered pixels, three-byte matches hardly ever beat three literals
constexpr int kMaxMatch = 258;
constexpr int kTooFar = 4096;     // a four-byte match from farther back costs more than four literals
// How hard the match search tries, which bounds the time.
constexpr int kMaxChain = 8;    // earlier places with the same hash looked at per search
constexpr int kGoodMatch = 8;   // after a match this long, the next place is searched only a quarter as far
constexpr int kLazyMatch = 16;  // after a match this long, the next place is not searched at all
constexpr int kNiceMatch = 64;  // a match this long ends the search
constexpr size_t kBlockSymbols = 1 << 14;  // literals and matches per block, each block with its own Huffman codes
constexpr size_t kIdatSize = 1 << 16;      // compressed bytes per IDAT chunk

// Lengths and distances of deflate (RFC 1951, 3.2.5).
constexpr u16 kLengthBase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
constexpr u8 kLengthExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
constexpr u16 kDistanceBase[30] = {1,   2,   3,   4,   5,   7,    9,    13,   17,   25,   33,   49,   65,    97,    129,
                                   193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
constexpr u8 kDistanceExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
// The order in which the lengths of the code length code are sent.
constexpr u8 kCodeLengthOrder[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};

constexpr std::array<u8, kMaxMatch + 1> makeLengthCodes() {
    std::array<u8, kMaxMatch + 1> t{};
    for (int c = 0; c < 29; c++)
        for (int l = kLengthBase[c]; l < kLengthBase[c] + (1 << kLengthExtra[c]) && l <= kMaxMatch; l++) t[l] = u8(c);
    return t;
}
// The length code of each match length, 0 for symbol 257 (258 is code 28, not 27 with all extra bits set).
constexpr std::array<u8, kMaxMatch + 1> kLengthCode = makeLengthCodes();

// The distance code of a distance from 1 to 32768.
inline int distanceCode(u32 distance) {
    const u32 d = distance - 1;
    if (d < 4) return int(d);
    const int top = int(std::bit_width(d)) - 1;  // the highest set bit, 2 to 14
    return 2 * top + int((d >> (top - 1)) & 1);
}

// The lengths of the fixed literal/length code (RFC 1951, 3.2.6).
constexpr int fixedLength(int symbol) { return symbol < 144 ? 8 : symbol < 256 ? 9 : symbol < 280 ? 7 : 8; }

inline u32 load32(const u8* p) {
    u32 v;
    memcpy(&v, p, 4);
    return v;
}
inline u64 load64(const u8* p) {
    u64 v;
    memcpy(&v, p, 8);
    return v;
}

// How many bytes at a and b agree, at most limit. b is the later place, so b + limit is still inside the data.
inline int matchLength(const u8* a, const u8* b, int limit) {
    int length = 0;
    while (length + 8 <= limit) {
        const u64 x = load64(a + length) ^ load64(b + length);
        if (x) {
            if constexpr (std::endian::native == std::endian::little) return length + std::countr_zero(x) / 8;
            else return length + std::countl_zero(x) / 8;
        }
        length += 8;
    }
    while (length < limit && a[length] == b[length]) length++;
    return length;
}

// Huffman code lengths of at most maxBits for symbols with the given counts (n up to 288). At least two symbols get a
// code even if fewer occur, so every code is complete: zlib rejects an incomplete code length code, and some decoders
// any incomplete code.
void huffmanLengths(const u32* freq, int n, int maxBits, u8* lengths) {
    struct Leaf {
        u32 freq;
        int symbol;
    };
    Leaf leaves[288];
    int m = 0;
    for (int i = 0; i < n; i++) {
        lengths[i] = 0;
        if (freq[i]) leaves[m++] = {freq[i], i};
    }
    for (int i = 0; i < n && m < 2; i++)
        if (!freq[i]) leaves[m++] = {1, i};
    std::sort(leaves, leaves + m, [](const Leaf& a, const Leaf& b) { return a.freq != b.freq ? a.freq < b.freq : a.symbol < b.symbol; });
    // Huffman's algorithm with two queues: the sorted leaves, and the inner nodes, which come out in increasing weight.
    u32 weight[2 * 288];
    int parent[2 * 288];
    for (int i = 0; i < m; i++) weight[i] = leaves[i].freq;
    int leaf = 0, inner = m;
    for (int k = m; k < 2 * m - 1; k++) {
        int pick[2];
        for (int& p : pick) p = (leaf < m && (inner >= k || weight[leaf] <= weight[inner])) ? leaf++ : inner++;
        weight[k] = weight[pick[0]] + weight[pick[1]];
        parent[pick[0]] = parent[pick[1]] = k;
    }
    // The depth of each leaf, where deeper than maxBits counts as maxBits for now.
    int depth[2 * 288], count[16] = {};
    depth[2 * m - 2] = 0;
    for (int k = 2 * m - 3; k >= 0; k--) {
        depth[k] = depth[parent[k]] + 1;
        if (k < m) count[std::min(depth[k], maxBits)]++;
    }
    // That can over-fill the code. Then, as miniz does it, a leaf at maxBits goes and a shorter leaf becomes two one level
    // further down, which keeps the number of leaves, until the code is exactly full.
    u32 total = 0;
    for (int b = 1; b <= maxBits; b++) total += u32(count[b]) << (maxBits - b);
    while (total > (1u << maxBits)) {
        count[maxBits]--;
        for (int b = maxBits - 1; b > 0; b--)
            if (count[b]) {
                count[b]--;
                count[b + 1] += 2;
                break;
            }
        total--;
    }
    // The most frequent symbols get the shortest codes.
    for (int b = 1, j = m; b <= maxBits; b++)
        for (int c = count[b]; c > 0; c--) lengths[leaves[--j].symbol] = u8(b);
}

// The canonical codes for the lengths (RFC 1951, 3.2.2), bit-reversed: deflate sends Huffman codes highest bit first and
// everything else lowest bit first.
void huffmanCodes(const u8* lengths, int n, u16* codes) {
    int count[16] = {};
    for (int i = 0; i < n; i++) count[lengths[i]]++;
    count[0] = 0;
    u32 next[16] = {};
    for (int b = 1; b < 16; b++) next[b] = (next[b - 1] + u32(count[b - 1])) << 1;
    for (int i = 0; i < n; i++) {
        const int length = lengths[i];
        const u32 code = length ? next[length]++ : 0;
        u32 reversed = 0;
        for (int b = 0; b < length; b++) reversed = (reversed << 1) | ((code >> b) & 1);
        codes[i] = u16(reversed);
    }
}

// Collects bits lowest first, as deflate packs them.
struct BitWriter {
    std::vector<u8>& out;
    u64 acc = 0;
    int count = 0;
    explicit BitWriter(std::vector<u8>& o) : out(o) {}
    // value must fit in n bits, and n be at most 32.
    void put(u32 value, int n) {
        acc |= u64(value) << count;
        count += n;
        if (count >= 32) {
            for (int i = 0; i < 4; i++) out.push_back(u8(acc >> (8 * i)));
            acc >>= 32;
            count -= 32;
        }
    }
    // Pads with zero bits to a whole byte and writes out everything held.
    void align() {
        for (; count > 0; count -= 8, acc >>= 8) out.push_back(u8(acc));
        acc = 0, count = 0;
    }
};

struct Token {
    u16 length;    // the byte, for a literal
    u16 distance;  // 0 for a literal
};

// Deflate (RFC 1951) of data that is all in memory, so the window is simply the bytes before the current place.
struct Deflate {
    const u8* data;
    size_t size;
    BitWriter bits;
    // Per hash, the newest place with it plus kWindow (0: none, which is always too far back); per place modulo the
    // window, the place before it with the same hash.
    std::vector<u32> head = std::vector<u32>(size_t(1) << kHashBits);
    std::vector<u32> prev = std::vector<u32>(kWindow);
    std::vector<Token> tokens;
    u32 litFreq[286] = {}, distFreq[30] = {};
    size_t blockStart = 0, done = 0;  // where the bytes of the current block start, and how far the tokens reach

    Deflate(const u8* d, size_t n, std::vector<u8>& out) : data(d), size(n), bits(out) { tokens.reserve(kBlockSymbols); }

    // Adds the place p (with at least kMinMatch bytes from it) to its hash chain and returns the place before it.
    u32 insert(size_t p) {
        const u32 h = (rd32(data + p) * 0x9E3779B1u) >> (32 - kHashBits);
        const u32 before = head[h];
        prev[p & (kWindow - 1)] = before;
        head[h] = u32(p) + kWindow;
        return before;
    }

    // The longest match for the bytes at p that is longer than best, among at most chain earlier places of the hash
    // chain that starts at e. Returns its length and sets distance, or returns 0.
    int longestMatch(size_t p, u32 e, int best, int chain, int& distance) const {
        const u8* cur = data + p;
        const int limit = int(std::min<size_t>(kMaxMatch, size - p));
        if (best >= limit) return 0;
        const u32 here = u32(p) + kWindow;
        int found = 0;
        // Places on the chain get older, so the first one out of the window ends it. Within the window, prev still holds
        // each place's predecessor: the next place sharing its slot comes kWindow bytes later, after p.
        for (; here - e < u32(kWindow) && chain > 0; chain--, e = prev[e & (kWindow - 1)]) {
            const u8* m = data + (e - kWindow);
            if (m[best] != cur[best] || load32(m) != load32(cur)) continue;
            const int length = matchLength(m, cur, limit);
            if (length > best) {
                best = found = length;
                distance = int(here - e);
                if (length >= kNiceMatch || length >= limit) break;
            }
        }
        return found;
    }

    void literal(u8 c) {
        tokens.push_back({c, 0});
        litFreq[c]++;
        done++;
        if (tokens.size() == kBlockSymbols) block(false);
    }

    void match(int length, int distance) {
        tokens.push_back({u16(length), u16(distance)});
        litFreq[257 + kLengthCode[length]]++;
        distFreq[distanceCode(u32(distance))]++;
        done += size_t(length);
        if (tokens.size() == kBlockSymbols) block(false);
    }

    void run() {
        size_t p = 0;
        int prevLength = 0, prevDistance = 0;  // the match found at p - 1
        bool pending = false;                  // the byte at p - 1 is not sent yet
        while (p < size) {
            int length = 0, distance = 0;
            if (p + kMinMatch <= size) {
                const u32 e = insert(p);
                if (prevLength < kLazyMatch) {
                    length = longestMatch(p, e, std::max(prevLength, kMinMatch - 1), prevLength >= kGoodMatch ? kMaxChain / 4 : kMaxChain, distance);
                    if (length == kMinMatch && distance > kTooFar) length = 0;
                }
            }
            if (prevLength >= kMinMatch && length <= prevLength) {
                // The match from p - 1 is at least as long as the one from here: it is sent, and the places it covers go
                // into the hash chains.
                match(prevLength, prevDistance);
                const size_t end = p - 1 + size_t(prevLength);
                for (p++; p < end; p++)
                    if (p + kMinMatch <= size) insert(p);
                prevLength = 0;
                pending = false;
            } else {
                // Lazy matching: the byte at p - 1 goes as a literal, and the match from here waits for what the next
                // place finds.
                if (pending) literal(data[p - 1]);
                pending = true;
                prevLength = length, prevDistance = distance;
                p++;
            }
        }
        if (pending) literal(data[size - 1]);
        block(true);
        bits.align();
    }

    void writeTokens(const u16* litCode, const u8* litLen, const u16* distCode, const u8* distLen) {
        for (const Token& t : tokens) {
            if (!t.distance) {
                bits.put(litCode[t.length], litLen[t.length]);
                continue;
            }
            const int lc = kLengthCode[t.length], dc = distanceCode(t.distance);
            bits.put(litCode[257 + lc], litLen[257 + lc]);
            if (kLengthExtra[lc]) bits.put(u32(t.length - kLengthBase[lc]), kLengthExtra[lc]);
            bits.put(distCode[dc], distLen[dc]);
            if (kDistanceExtra[dc]) bits.put(u32(t.distance - kDistanceBase[dc]), kDistanceExtra[dc]);
        }
        bits.put(litCode[256], litLen[256]);
    }

    // The bytes of the block as stored blocks of at most 65535 bytes.
    void stored(bool last) {
        size_t at = blockStart;
        do {
            const size_t n = std::min<size_t>(65535, done - at);
            bits.put(last && at + n == done, 1);
            bits.put(0, 2);
            bits.align();
            std::vector<u8>& out = bits.out;
            out.push_back(u8(n)), out.push_back(u8(n >> 8)), out.push_back(u8(~n)), out.push_back(u8(~n >> 8));
            out.insert(out.end(), data + at, data + at + n);
            at += n;
        } while (at < done);
    }

    // Sends the tokens collected as one block, with Huffman codes made for them, with the fixed codes or stored,
    // whichever is smallest.
    void block(bool last) {
        litFreq[256] = 1;  // the end of the block
        u8 litLen[286], distLen[30], clLen[19];
        huffmanLengths(litFreq, 286, 15, litLen);
        huffmanLengths(distFreq, 30, 15, distLen);
        int nLit = 286, nDist = 30, nCl = 19;
        while (nLit > 257 && !litLen[nLit - 1]) nLit--;
        while (nDist > 1 && !distLen[nDist - 1]) nDist--;
        // The code lengths, run-length coded with the symbols 16 (the last length 3 to 6 times), 17 and 18 (3 to 10
        // and 11 to 138 zeros) of the code length code. Each list is coded on its own, so no run crosses from one into
        // the other.
        u8 rle[286 + 30], rleExtra[286 + 30];
        int nRle = 0;
        u32 clFreq[19] = {};
        auto add = [&](int symbol, int extra) {
            rle[nRle] = u8(symbol), rleExtra[nRle] = u8(extra);
            nRle++;
            clFreq[symbol]++;
        };
        auto runs = [&](const u8* len, int n) {
            for (int i = 0; i < n;) {
                const int v = len[i];
                int run = 1;
                while (i + run < n && len[i + run] == v) run++;
                i += run;
                if (v == 0) {
                    for (; run >= 11; run -= std::min(run, 138)) add(18, std::min(run, 138) - 11);
                    if (run >= 3) add(17, run - 3), run = 0;
                } else {
                    add(v, 0), run--;
                    for (; run >= 3; run -= std::min(run, 6)) add(16, std::min(run, 6) - 3);
                }
                for (; run > 0; run--) add(v, 0);
            }
        };
        runs(litLen, nLit);
        runs(distLen, nDist);
        huffmanLengths(clFreq, 19, 7, clLen);
        while (nCl > 4 && !clLen[kCodeLengthOrder[nCl - 1]]) nCl--;
        auto rleBits = [](int symbol) { return symbol == 16 ? 2 : symbol == 17 ? 3 : symbol == 18 ? 7 : 0; };

        // The size of each way in bits. The extra bits of lengths and distances are the same with either code.
        u64 extra = 0;
        for (int c = 0; c < 29; c++) extra += u64(litFreq[257 + c]) * kLengthExtra[c];
        for (int c = 0; c < 30; c++) extra += u64(distFreq[c]) * kDistanceExtra[c];
        u64 dynamicBits = 3 + 14 + 3 * u64(nCl) + extra, fixedBits = 3 + extra;
        for (int i = 0; i < nRle; i++) dynamicBits += u64(clLen[rle[i]] + rleBits(rle[i]));
        for (int s = 0; s < 286; s++) dynamicBits += u64(litFreq[s]) * litLen[s], fixedBits += u64(litFreq[s]) * u64(fixedLength(s));
        for (int c = 0; c < 30; c++) dynamicBits += u64(distFreq[c]) * distLen[c], fixedBits += u64(distFreq[c]) * 5;
        const size_t bytes = done - blockStart, pieces = std::max<size_t>(1, (bytes + 65534) / 65535);
        const u64 storedBits = (u64(bytes) + 5 * u64(pieces)) * 8;

        if (storedBits < std::min(dynamicBits, fixedBits)) {
            stored(last);  // incompressible, like noise
        } else if (fixedBits <= dynamicBits) {
            u8 fixedLit[288], fixedDist[30];
            for (int s = 0; s < 288; s++) fixedLit[s] = u8(fixedLength(s));
            std::fill(fixedDist, fixedDist + 30, u8(5));
            u16 litCode[288], distCode[30];
            huffmanCodes(fixedLit, 288, litCode);
            huffmanCodes(fixedDist, 30, distCode);
            bits.put(last, 1);
            bits.put(1, 2);
            writeTokens(litCode, fixedLit, distCode, fixedDist);
        } else {
            bits.put(last, 1);
            bits.put(2, 2);
            bits.put(u32(nLit - 257), 5);
            bits.put(u32(nDist - 1), 5);
            bits.put(u32(nCl - 4), 4);
            for (int i = 0; i < nCl; i++) bits.put(clLen[kCodeLengthOrder[i]], 3);
            u16 clCode[19], litCode[286], distCode[30];
            huffmanCodes(clLen, 19, clCode);
            huffmanCodes(litLen, 286, litCode);
            huffmanCodes(distLen, 30, distCode);
            for (int i = 0; i < nRle; i++) {
                bits.put(clCode[rle[i]], clLen[rle[i]]);
                if (rle[i] >= 16) bits.put(rleExtra[i], rleBits(rle[i]));
            }
            writeTokens(litCode, litLen, distCode, distLen);
        }
        tokens.clear();
        std::fill(std::begin(litFreq), std::end(litFreq), 0u);
        std::fill(std::begin(distFreq), std::end(distFreq), 0u);
        blockStart = done;
    }
};

// A zlib stream (RFC 1950) of the data.
std::vector<u8> zlib(const u8* data, size_t size) {
    std::vector<u8> out{0x78, 0x9C};  // deflate with a 32 KB window
    out.reserve(size / 8 + 1024);
    Deflate deflate(data, size, out);
    deflate.run();
    be32(out, adler32(data, size));
    return out;
}

}  // namespace

bool writePng(const fs::path& path, const u32* rgba, int w, int h) {
    if (!rgba || w <= 0 || h <= 0) return false;
    // Alpha goes into the file only when some pixel is not opaque, so screenshots take three bytes a pixel.
    u32 all = 0xFFFFFFFFu;
    for (size_t i = 0, n = size_t(w) * size_t(h); i < n; i++) all &= rgba[i];
    const bool opaque = (all >> 24) == 0xFF;
    const int bpp = opaque ? 3 : 4;
    const size_t stride = size_t(w) * size_t(bpp) + 1;
    // The compressor keeps places in 32 bits.
    if (stride * size_t(h) > 0xF0000000u) return false;
    std::vector<u8> raw(stride * size_t(h));
    filterRows(rgba, w, h, bpp, raw.data());
    const std::vector<u8> z = zlib(raw.data(), raw.size());
    std::vector<u8> out{0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    out.reserve(z.size() + z.size() / kIdatSize * 12 + 64);
    const u8 ihdr[13] = {u8(w >> 24), u8(w >> 16), u8(w >> 8), u8(w), u8(h >> 24), u8(h >> 16), u8(h >> 8), u8(h), 8, u8(opaque ? 2 : 6), 0, 0, 0};
    chunk(out, "IHDR", ihdr, sizeof ihdr);
    for (size_t at = 0; at < z.size(); at += kIdatSize) chunk(out, "IDAT", z.data() + at, std::min(kIdatSize, z.size() - at));
    chunk(out, "IEND", nullptr, 0);
#ifdef _WIN32
    FILE* f = _wfopen(path.c_str(), L"wb");
#else
    FILE* f = fopen(path.c_str(), "wb");
#endif
    if (!f) return false;
    const bool ok = fwrite(out.data(), 1, out.size(), f) == out.size();
    return fclose(f) == 0 && ok;
}
