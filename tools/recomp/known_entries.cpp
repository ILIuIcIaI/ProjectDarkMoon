// Function entries the interpreter ran while the game ran (gmrun with GM_INTERP_STATS), for the versions of the game
// this program knows. A player's PC has no such list of its own, and without them the first two minutes of the game
// run 120 million more instructions in the interpreter (about 8 % slower). Addresses only (bit 0 set: Thumb code), by
// the hash of the version's code.bin.
#include <iterator>

#include "analyze.h"

namespace recomp {

namespace {

// Europe (CTR-P-AGGP)
constexpr u32 kEurope[] = {
    0x00100DC9u, 0x00100DE9u, 0x001015CBu, 0x00101F27u, 0x00101F47u, 0x001024DDu, 0x00103C49u, 0x00103C59u, 0x00103C95u, 0x00105D84u, 0x00105E20u,
    0x00119F78u, 0x0012B3E4u, 0x001E80CCu, 0x001EE184u, 0x001FBB6Cu, 0x00203B24u, 0x002088B4u, 0x0021E0C0u, 0x00236990u, 0x0024AB20u, 0x0025105Cu,
    0x00255828u, 0x00259D9Cu, 0x00274ED8u, 0x00280F98u, 0x00282248u, 0x0028FC34u, 0x002FE7C5u, 0x00302061u, 0x0030213Du, 0x0030217Du, 0x0036A588u,
    0x00381310u, 0x00387EA4u, 0x0042C824u, 0x004DEC30u, 0x004E0ECCu, 0x00545024u, 0x0057D398u, 0x00684280u, 0x00845414u, 0x008458B0u};

// America (CTR-P-AGGE)
constexpr u32 kAmerica[] = {
    0x00100DC9u, 0x00100DE9u, 0x001015CBu, 0x00101F27u, 0x00101F47u, 0x001024DDu, 0x00103C49u, 0x00103C59u, 0x00103C95u, 0x00105D84u, 0x00105E20u,
    0x00119F78u, 0x0012B3E4u, 0x001E80D4u, 0x001EE18Cu, 0x00203B2Cu, 0x0021E0C8u, 0x0024AB28u, 0x00251064u, 0x00255830u, 0x00280FA0u, 0x00282250u,
    0x002FE7CDu, 0x00302069u, 0x00302145u, 0x00302185u, 0x0036A590u, 0x00381318u, 0x00387EACu, 0x00412B88u, 0x0042C82Cu, 0x004DEC38u, 0x004E0ED4u,
    0x0054502Cu, 0x0057D3A0u, 0x00633594u, 0x00643140u, 0x00787988u, 0x0078814Cu, 0x00788794u, 0x00788CD8u, 0x00789DDCu, 0x0078FA48u, 0x00845424u,
    0x008458C0u, 0x00854E34u};

struct Known {
    u64 codeHash;
    const u32* entries;
    size_t count;
};
constexpr Known kKnown[] = {{0x70CBE158156AC2BAull, kEurope, std::size(kEurope)}, {0xD9A7E5EDEF06E483ull, kAmerica, std::size(kAmerica)}};

}  // namespace

std::vector<u32> builtInEntries(u64 codeHash) {
    for (const Known& k : kKnown)
        if (k.codeHash == codeHash) return {k.entries, k.entries + k.count};
    return {};
}

}  // namespace recomp
