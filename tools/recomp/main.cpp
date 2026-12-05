// gmrecomp: the recompiler. Finds the functions in the imported game code and turns them into C++.
//   gmrecomp [game folder] [--gen] [--kit folder]   default: userdata/game next to the program
// With --gen it also writes the C++ code for every function to userdata/recomp/gen (local only, never shared), to look
// at or to build a game module from by hand. --kit writes the other files a module is compiled from (core/arm/kit.h)
// into the folder and prints the flags and the module's file name.
#include <cstdio>

#include "analyze.h"
#include "codegen.h"
#include "core/arm/kit.h"
#include "core/patches.h"

int main(int argc, char** argv) {
    fs::path game = gameDir(), kitDir;
    bool gen = false;
    for (int i = 1; i < argc; i++) {
        if (std::string(argv[i]) == "--gen") gen = true;
        else if (std::string(argv[i]) == "--kit" && i + 1 < argc) kitDir = argv[++i];
        else game = argv[i];
    }
    recomp::Image image;
    std::string error;
    if (!image.load(game / "code.bin", game / "exheader.bin", error)) {
        fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }
    recomp::Analysis analysis;
    // Entries the game ran in the interpreter, kept per version of the game: the file name carries the hash of its code.
    analysis.knownEntries = recomp::foundEntries(arm::recompFolder(game), image.codeHash);
    analysis.run(image);
    printf("Entries found while running: %zu, %u used\n", analysis.knownEntries.size(), analysis.knownEntriesUsed);
    fputs(analysis.report().c_str(), stdout);
    // Beside the game folder: userdata/recomp.
    const fs::path out = arm::recompFolder(game) / "functions.txt";
    if (!analysis.writeFunctions(out)) fprintf(stderr, "Could not write %s\n", out.string().c_str());
    if (!analysis.writeMarks(out.parent_path() / "marks.bin")) fprintf(stderr, "Could not write marks.bin\n");
    if (gen) {
        recomp::CodegenStats st;
        if (!recomp::generate(image, analysis, out.parent_path() / "gen", st, error)) {
            fprintf(stderr, "%s\n", error.c_str());
            return 1;
        }
        printf("Code generator: %u functions, %u instructions (%u through the interpreter core), %u jump tables, %u files\n", st.functions,
               st.instructions, st.generic, st.jumpTables, st.files);
    }
    if (!kitDir.empty()) {
        if (!arm::writeKit(kitDir, error)) {
            fprintf(stderr, "%s\n", error.c_str());
            return 1;
        }
        const arm::Kit& kit = arm::kit();
        printf("Kit %08X: %zu files\nFlags: %s -DGM_KIT_HASH=0x%08Xu\nModule: %s\n", kit.hash, kit.files.size(), kit.flags, kit.hash,
               arm::moduleFileName(image.codeHash ^ patches::tableId()).c_str());
    }
    return 0;
}
