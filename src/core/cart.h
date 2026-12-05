// Reading the cartridge image: the NCSD container and the game's NCCH partition, and importing the game into
// userdata/game, checked against every hash the image carries. Only decrypted images are imported.
#pragma once
#include <functional>
#include <vector>

#include "common.h"
#include "core/crypto.h"

namespace cart {

// The game the port is made for: Luigi's Mansion 2 / Dark Moon. Every version's product code starts with this
// (CTR-P-AGGP Europe, CTR-P-AGGE America, CTR-P-AGGJ Japan); the European and the American one are tested.
constexpr const char* kProductFamily = "CTR-P-AGG";
constexpr const char* kProductCode = "CTR-P-AGGP";
constexpr u64 kTitleId = 0x0004000000076500ull;
// SHA-256 of the decompressed code of the tested releases, and which one it is.
struct KnownBuild {
    const char* codeSha256;
    const char* name;
};
constexpr KnownBuild kKnownBuilds[] = {
    {"FEEAA71350C2712C5402FBEEFA9BE4AAED0A77442DF43AF0C14326B2524CA2C8", "European"},
    {"0E1BC13F4202F09F290755E2F15AD3D9D3448EF1A333FEF6DF4F3131EC358EB9", "American"},
};
// The tested release with this code, or nullptr.
inline const KnownBuild* knownBuild(const std::string& codeSha256) {
    for (const KnownBuild& k : kKnownBuilds)
        if (codeSha256 == k.codeSha256) return &k;
    return nullptr;
}

struct Info {
    fs::path source;
    u64 fileSize = 0;
    std::string productCode;   // CTR-P-AGGP
    std::string makerCode;     // 01 = Nintendo
    u64 titleId = 0;
    u16 ncchVersion = 0;
    bool encrypted = false;    // The image is still encrypted: not imported.
    bool seedCrypto = false;   // What the header says about the encryption (for the log).
    int cryptoMethod = 0;
    std::string sdkVersion;    // From the plain region, e.g. CTR_SDK-4_2_3_200_none.
    std::string region;        // Europe, USA, Japan, ...
    // Filled by the import.
    std::string appName;       // From the extended header.
    u32 textAddr = 0, textSize = 0, roSize = 0, dataSize = 0, bssSize = 0;
    u64 codeSize = 0, romfsSize = 0;
    u32 romfsFiles = 0;
    std::string codeSha256;
    bool knownBuild = false;
};

// Looks at an image's headers.
bool inspect(const fs::path& image, Info& info, std::string& error);

// Called during the import with bytes done, bytes in all and what is being done; returning false
// stops it.
using Progress = std::function<bool(u64 done, u64 total, const std::string& stage)>;

// Checks a decrypted image and imports the game into gameDir() (or target). On failure, error says in plain words
// what is wrong and what to do. selfTest: the self-test's made-up image (logged as such).
bool import(const fs::path& image, const Progress& progress, Info& info, std::string& error, const fs::path& target = gameDir(),
            bool selfTest = false);

// Whether a complete import is in gameDir(), and what it holds.
bool isImported();
bool importedInfo(Info& info);

// The cartridge image lying next to the program, if exactly one lies there (howMany, when given, gets how many do).
fs::path findImageNextToProgram(int* howMany = nullptr);

// Decompresses the 3DS ExeFS code format (LZ backwards from the end). Returns false on bad data.
bool decompressCode(const std::vector<u8>& in, std::vector<u8>& out);

// Builds small test images and imports them; returns an empty string or what failed.
std::string selfTest();

}  // namespace cart
