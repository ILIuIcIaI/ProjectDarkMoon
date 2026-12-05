// Finds the game's code: every function reachable from the entry point and from the function pointers in
// its data, in ARM and Thumb mode, with the literal pools and jump tables in between. This is the first
// stage of the recompiler; the code generator works from its function list.
#pragma once

#include <map>
#include <string>
#include <vector>

#include "common.h"

namespace recomp {

// The game's code as the 3DS loader lays it out in memory.
struct Image {
    u32 textAddr = 0, textSize = 0, roAddr = 0, roSize = 0, dataAddr = 0, dataSize = 0;
    std::vector<u8> bytes;  // From textAddr to the end of data.
    u64 codeHash = 0;       // Of code.bin as imported (the engine checks it against the game it loads).

    bool load(const fs::path& code, const fs::path& exheader, std::string& error);
    bool inText(u32 a) const { return a >= textAddr && a < textAddr + textSize; }
    bool inImage(u32 a, u32 n) const { return a >= textAddr && a - textAddr + u64(n) <= bytes.size(); }
    u32 r32(u32 a) const { return rd32(bytes.data() + (a - textAddr)); }
    u16 r16(u32 a) const { return rd16(bytes.data() + (a - textAddr)); }
};

// What each halfword of the text segment turned out to be.
enum Mark : u8 { kUnknown, kArm, kThumb, kLiteral, kTable };

struct Function {
    u32 addr = 0;
    bool thumb = false;
    u32 instructions = 0;
    bool fromPointer = false;    // Found only through a pointer in the data, not through a call.
    bool indirectJumps = false;  // Has a jump whose targets are not known statically.
    bool rejected = false;       // A pointer seed that did not decode as code.
};

struct Analysis {
    const Image* image = nullptr;
    std::vector<u8> marks;               // One per halfword of text.
    std::map<u64, Function> functions;  // Key: address << 1 | thumb.
    std::map<u32, u32> svcs;             // SVC number -> count.
    std::vector<std::string> problems;
    std::vector<std::pair<std::string, u32>> failureKinds;  // Why pointer candidates were rejected.
    u32 switchTables = 0, switchCases = 0, thumbSwitchHelpers = 0, acceptedSeeds = 0, rejectedSeeds = 0, acceptedGapSeeds = 0;

    // Function entries found while the game ran (userdata/recomp/entries-<code hash>.txt): certain code, seeded first.
    std::vector<u32> knownEntries;
    u32 knownEntriesUsed = 0;
    void run(const Image& image);
    std::string report() const;
    bool writeFunctions(const fs::path& path) const;
    bool writeMarks(const fs::path& path) const;  // The marks, one byte per halfword of text.
};

// Function entries the interpreter ran while the game ran, for Analysis::knownEntries, in address order: the ones the
// program knows for this version of the game (builtInEntries) and those in entries-<code hash>.txt in the recomp
// folder (written by gmrun with GM_INTERP_STATS).
std::vector<u32> foundEntries(const fs::path& recompFolder, u64 codeHash);
std::vector<u32> builtInEntries(u64 codeHash);  // known_entries.cpp

}  // namespace recomp
