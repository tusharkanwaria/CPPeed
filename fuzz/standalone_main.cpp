// Driver for the fuzz targets when libFuzzer is not available (e.g. GCC builds): runs
// the files given on the command line, or a budget of random and mutated inputs. With
// Clang, build with -fsanitize=fuzzer instead for coverage-guided fuzzing.
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <random>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size);

int main(int argc, char** argv) {
    if (argc > 1) {
        for (int i = 1; i < argc; ++i) {
            std::ifstream f(argv[i], std::ios::binary);
            std::vector<std::uint8_t> d((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            LLVMFuzzerTestOneInput(d.data(), d.size());
        }
        return 0;
    }
    const char* env = std::getenv("CPEED_FUZZ_ITERATIONS");
    const long iterations = env ? std::atol(env) : 20000;
    std::mt19937_64 rng(12345);
    // CPEED_FUZZ_SEED: a valid input to start mutating from (and to return to now and then).
    std::vector<std::uint8_t> seed;
    if (const char* s = std::getenv("CPEED_FUZZ_SEED")) {
        std::ifstream f(s, std::ios::binary);
        seed.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    }
    std::vector<std::uint8_t> prev = seed;
    for (long it = 0; it < iterations; ++it) {
        std::vector<std::uint8_t> d;
        if (!seed.empty() && it % 16 == 0) prev = seed;
        if (!prev.empty() && (rng() % 2 || !seed.empty())) {  // mutate the previous input
            d = prev;
            const int edits = 1 + static_cast<int>(rng() % 8);
            for (int e = 0; e < edits; ++e) {
                switch (rng() % 4) {
                    case 0: d[rng() % d.size()] ^= static_cast<std::uint8_t>(1u << (rng() % 8)); break;
                    case 1: d[rng() % d.size()] = static_cast<std::uint8_t>(rng()); break;
                    case 2: d.insert(d.begin() + static_cast<std::ptrdiff_t>(rng() % (d.size() + 1)), static_cast<std::uint8_t>(rng())); break;
                    default: if (d.size() > 1) d.erase(d.begin() + static_cast<std::ptrdiff_t>(rng() % d.size())); break;
                }
                if (d.empty()) d.push_back(0);
            }
        } else {
            d.resize(rng() % 1024);
            // Bias towards small values and printable bytes, which reach deeper into
            // length-prefixed and text formats than uniform noise.
            for (auto& b : d) b = static_cast<std::uint8_t>(rng() % 3 == 0 ? rng() % 64 : rng() % 3 == 0 ? 32 + rng() % 95 : rng());
        }
        LLVMFuzzerTestOneInput(d.data(), d.size());
        prev = std::move(d);
    }
    std::printf("%ld inputs, no crashes\n", iterations);
    return 0;
}
