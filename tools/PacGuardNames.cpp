// SPDX-License-Identifier: BSD-2-Clause-Patent
// Generate fail-stop opaque method names with the original 16-bit ABI salts.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

static uint64_t rot(uint64_t v, unsigned n) { return (v << n) | (v >> (64 - n)); }
static uint16_t discriminator(const std::string &text) {
    const uint64_t k0 = 0x794a1079ebc9d4b5ULL, k1 = 0xd48187421b8bec6fULL;
    uint64_t a = 0x736f6d6570736575ULL ^ k0, b = 0x646f72616e646f6dULL ^ k1;
    uint64_t c = 0x6c7967656e657261ULL ^ k0, d = 0x7465646279746573ULL ^ k1;
    auto rounds = [&](unsigned count) {
        while (count--) {
            a += b; b = rot(b, 13) ^ a; a = rot(a, 32);
            c += d; d = rot(d, 16) ^ c;
            a += d; d = rot(d, 21) ^ a;
            c += b; b = rot(b, 17) ^ c; c = rot(c, 32);
        }
    };
    const auto *p = reinterpret_cast<const unsigned char *>(text.data());
    size_t full = text.size() & ~size_t(7);
    for (size_t i = 0; i < full; i += 8) {
        uint64_t m = 0;
        for (unsigned n = 0; n != 8; ++n) m |= uint64_t(p[i + n]) << (8 * n);
        d ^= m; rounds(2); a ^= m;
    }
    uint64_t tail = uint64_t(text.size()) << 56;
    for (size_t i = full; i < text.size(); ++i) tail |= uint64_t(p[i]) << (8 * (i - full));
    d ^= tail; rounds(2); a ^= tail; c ^= 0xff; rounds(4);
    return uint16_t((a ^ b ^ c ^ d) % 0xffff + 1);
}

int main(int argc, char **argv) {
    if (discriminator("_ZN9ApplePMGR25getPMGRAONSecuritySetOnlyEv") != 16357 ||
        discriminator("_ZN9ApplePMGR25setPMGRAONSecuritySetOnlyEj") != 7470) return 2;
    const std::string suffix = argc == 2 ? argv[1] : "v";
    std::map<unsigned, std::vector<unsigned>> needed;
    unsigned slot, salt;
    size_t pending = 0;
    while (std::scanf("%u %u", &slot, &salt) == 2) { needed[salt].push_back(slot); ++pending; }
    for (unsigned index = 0; pending && index < 10000000; ++index) {
        std::string name = (suffix == "v" ? "padGuard" : "padWrite") + std::to_string(index);
        std::string mangled = "_ZN9ApplePMGR" + std::to_string(name.size()) + name + "E" + suffix;
        auto it = needed.find(discriminator(mangled));
        if (it == needed.end() || it->second.empty()) continue;
        std::printf("%u %s\n", it->second.back(), name.c_str());
        it->second.pop_back(); --pending;
    }
    return pending ? 3 : 0;
}
