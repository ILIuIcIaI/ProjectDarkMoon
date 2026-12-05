// gmfxc: compiles an HLSL file with Direct3D's compiler and prints the result (for testing shader translations).
//   gmfxc file entry profile
#include <windows.h>
#include <d3dcompiler.h>

#include <cstdio>
#include <string>
#include <vector>

int main(int argc, char** argv) {
    if (argc < 4) return 2;
    FILE* f = fopen(argv[1], "rb");
    if (!f) return 1;
    std::string src;
    char b[65536];
    size_t n;
    while ((n = fread(b, 1, sizeof b, f)) > 0) src.append(b, n);
    fclose(f);
    ID3DBlob *code = nullptr, *err = nullptr;
    const DWORD t0 = GetTickCount();
    HRESULT hr = D3DCompile(src.data(), src.size(), argv[1], nullptr, nullptr, argv[2], argv[3], D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, &code, &err);
    if (err) fputs((const char*)err->GetBufferPointer(), stdout);
    printf("%s in %lu ms, %zu bytes\n", SUCCEEDED(hr) ? "ok" : "FAILED", GetTickCount() - t0, code ? (size_t)code->GetBufferSize() : 0);
    return SUCCEEDED(hr) ? 0 : 1;
}
