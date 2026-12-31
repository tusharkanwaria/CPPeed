// The first N messages of an ITCH BinaryFILE: itch_prefix IN OUT N. Prints the ITCH
// time of the last one. Used to make a slice of a day that fits in memory for A/B runs.
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <vector>
int main(int argc, char** argv) {  // prefix IN OUT N: first N length-prefixed messages
    if (argc < 4) {
        std::fprintf(stderr, "usage: itch_prefix IN OUT N\n");
        return 2;
    }
    FILE* in = std::fopen(argv[1], "rb");
    FILE* out = std::fopen(argv[2], "wb");
    if (!in || !out) {
        std::perror(!in ? argv[1] : argv[2]);
        return 1;
    }
    const long long n = std::atoll(argv[3]);
    std::vector<unsigned char> buf(70000);
    unsigned long long last_ts = 0;
    for (long long k = 0; k < n; ++k) {
        unsigned char h[2]; if (std::fread(h, 1, 2, in) != 2) break;
        unsigned len = h[0] << 8 | h[1]; if (std::fread(buf.data(), 1, len, in) != len) break;
        std::fwrite(h, 1, 2, out); std::fwrite(buf.data(), 1, len, out);
        if (len >= 11) { last_ts = 0; for (int i = 5; i < 11; ++i) last_ts = last_ts << 8 | buf[i]; }
    }
    std::fclose(out);
    std::printf("last timestamp %02llu:%02llu:%02llu\n", last_ts / 3600000000000ull, last_ts / 60000000000ull % 60, last_ts / 1000000000ull % 60);
}
