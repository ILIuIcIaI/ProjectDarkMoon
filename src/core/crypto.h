// SHA-256, written out in plain C++ so the core needs no system crypto library on any platform.
#pragma once
#include <array>

#include "common.h"

namespace crypto {

class Sha256 {
public:
    Sha256();
    void update(const void* data, size_t size);
    std::array<u8, 32> finish();

private:
    void block(const u8* p);
    u32 h_[8];
    u8 buf_[64];
    u64 total_ = 0;
    size_t used_ = 0;
};
std::array<u8, 32> sha256(const void* data, size_t size);

// Known-answer tests for SHA-256; returns an empty string or what failed.
std::string selfTest();

}  // namespace crypto
