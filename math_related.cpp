// random crypto tests, basic profiler, and some dsp functions
#include <windows.h>
#include <iostream>
#include <intrin.h>

double shannon_entropy(const uint32_t* data, int count)
{
    // Count frequencies
    uint32_t freq[65536] = { 0 };

    for (int i = 0; i < count; i++)
        freq[data[i] & 0xFFFF]++;

    double H = 0.0;
    for (int i = 0; i < 65536; i++)
    {
        if (freq[i] == 0) continue;

        double p = (double)freq[i] / count;
        H -= p * (log(p) / log(2.0));
    }
    return H;
}

void bit_entropy(const uint32_t* data, int count)
{
    for (int bit = 0; bit < 32; bit++)
    {
        int ones = 0;
        for (int i = 0; i < count; i++)
            ones += (data[i] >> bit) & 1;

        double p = (double)ones / count;
        double H = 0.0;

        if (p > 0.0 && p < 1.0)
            H = -(p * log2(p) + (1 - p) * log2(1 - p));

        printf("Bit %2d: H = %.4f\n", bit, H);
    }
}

bool checkForRdrand() {
    int cpuInfo[4] = { 0 };
    __cpuid(cpuInfo, 1);

    if (cpuInfo[2] & (1 << 30)) {
        return true;
    }
    return false;
}

uint64_t rdrand64() {
    uint64_t val = 0;

    // check for if rdrand doesnt exist to prevent full failure
    if (!checkForRdrand()) {
        LARGE_INTEGER t;
        QueryPerformanceCounter(&t);
        val = t.QuadPart;
    }
    else {
        int success = 0;
        while (!success) {
            // _rdrand64_step returns 1 if successful and 0 if fails or busy
            success = _rdrand64_step(&val);
        }
    }
    return val;
}

int simple_rand(int minval, int maxval) {
    uint64_t result;
    uint64_t range = (uint64_t)(maxval - minval + 1);
    // for uniformity
    uint64_t limit = UINT64_MAX - (UINT64_MAX % range);
    do {
        result = rdrand64();
    } while (result >= limit);
    result %= range;

    return (minval + static_cast<int>(result));
}

class splitMix64 {
private:
    uint64_t seed_splitmix64;
    // floor( ( (1+sqrt(5))/2 ) * 2**64 MOD 2**64)
    uint64_t goldenGamma = 0x9E3779B97F4A7C15;
    uint64_t constant1 = 0xbf58476d1ce4e5b9;
    uint64_t constant2 = 0x94d049bb133111eb;

    // get random number and modifies seed[0]
    inline uint64_t splitmix64_splittablerandom(uint64_t* seed) {
        uint64_t z = (*seed += goldenGamma);
        z = (z ^ (z >> 30)) * constant1;
        z = (z ^ (z >> 27)) * constant2;
        return z ^ (z >> 31);
    }

public:
    inline void splitmix64_seed(uint64_t seedGiven) {
        seed_splitmix64 = seedGiven;
    }

    uint64_t splitmix64() {
        return splitmix64_splittablerandom(&seed_splitmix64);
    }

    uint32_t splitmix32() {
        return (uint32_t)splitmix64();
    }

    int splitmixint() {
        return (int)splitmix64();
    }
};

uint64_t splitmix64Call(splitMix64* sm) {
    uint64_t result = 0;

    sm->splitmix64_seed(__rdtsc());

    result = sm->splitmix64();

    return result;
}

// splitmix64 with rtds as the seed
int other_rand(int minval, int maxval, splitMix64* sm) {
    uint64_t result = 0;
    uint64_t range = (uint64_t)(maxval - minval + 1);
    // for uniformity
    uint64_t limit = UINT64_MAX - (UINT64_MAX % range);
    do {
        result = splitmix64Call(sm);
    } while (result >= limit);
    result %= range;

    return (minval + static_cast<int>(result));
}

void profile_rands(int min, int max, int iterations, splitMix64* sm)
{
    volatile uint64_t sink = 0;

    int cpuInfo[4];
    __cpuid(cpuInfo, 0);

    uint64_t start_rdrand = __rdtsc();

    for (int i = 0; i < iterations; i++) {
        sink ^= simple_rand(min, max);
    }

    uint64_t end_rdrand = __rdtsc();
    __cpuid(cpuInfo, 0);

    uint64_t profiler_rdrand_results = (end_rdrand - start_rdrand) / iterations;

    __cpuid(cpuInfo, 0);

    uint64_t start_sm = __rdtsc();

    for (int i = 0; i < iterations; i++) {
        sink ^= other_rand(min, max, sm);
    }

    uint64_t end_sm = __rdtsc();
    __cpuid(cpuInfo, 0);

    uint64_t profiler_sm_results = (end_sm - start_sm) / iterations;

    printf("\n=== Instruction Profiling (cycles per call) ===\n");
    printf("RNG 1:     %llu cycles\n", profiler_rdrand_results);
    printf("RNG 2: %llu cycles\n", profiler_sm_results);
    return;
}

//pseudocode for welford algo
// variance(samples):
// M : = 0
// S : = 0
// for k from 1 to N :
// x: = samples[k]
// oldM : = M
// M : = M + (x - M) / k
// S : = S + (x - M) * (x - oldM)
// return S / (N - 1)
struct Welford {
private:
    float mean;
    float count;
    float m2;

public:
    Welford() {
        mean = 0.0f;
        count = 0.0f;
        m2 = 0.0f;
    }

    void add_sample_variable(float x) {
        count += 1.0f;
        float old_mean = mean;
        mean += (x - mean) / count;
        m2 += (x - old_mean) * (x - mean);
    }

    void remove_sample_variable(float x) {
        if (count <= 1.0f)
        {
            mean = 0.0f;
            m2 = 0.0f;
            count = 0.0f;
            return;
        }

        count -= 1.0f;
        float new_mean = mean;
        mean -= (x - mean) / count;
        m2 -= (x - new_mean) * (x - mean);
        if (m2 < 0.0f) {
            m2 = 0.0f;
        }
    }

    void setup_welford_sample(float* samples, uint64_t size) {
        for (uint64_t i = 0; i < size; i++) {
            add_sample_variable(samples[i]);
        }
    }

    float get_mean() {
        return mean;
    }

    float get_count() {
        return count;
    }

    float get_variance() {
        if (count <= 0.0f) {
            return 0.0f;
        }
        return m2 / count;
    }

    float get_sample_variance() {
        if (count <= 1.0f) {
            return 0.0f;
        }
        return m2 / (count - 1);
    }

    float get_stddev() {
        return sqrtf(get_variance());
    }
};

// Blackman-Harris (a0 = 0.35875, a1 = 0.48829, a2 = 0.14128, a3 = 0.01168)
// w(n) = a0 - a1cos((2pi * n) / N - 1) + a2cos((4pi * n) / N - 1) + a3cos((6pi * n) / N - 1)
static constexpr float bh_a0 = 0.35875f;
static constexpr float bh_a1 = 0.48829f;
static constexpr float bh_a2 = 0.14128f;
static constexpr float bh_a3 = 0.01168f;

void apply_blackman_harris(float* signal, int n)
{
    float inv = 1.0f / (float)(n - 1);
    float pi = 3.14159265358979323846f;
    for (int k = 0; k < n; ++k)
    {
        float t = (float)k * inv;
        float w = bh_a0 - bh_a1 * cosf(2.0f * pi * t) + bh_a2 * cosf(4.0f * pi * t) - bh_a3 * cosf(6.0f * pi * t);
        signal[k] *= w;
    }
}

void test_crypto() {
    const int MIN = 100000;
    const int MAX = 300000;
    const int COUNT = 100000;
    splitMix64 sm;
    profile_rands(MIN, MAX, COUNT, &sm);

    uint32_t samplesA[10000];
    uint32_t samplesB[10000];

    // Generate samples
    for (int i = 0; i < COUNT; i++)
    {
        int g = simple_rand(MIN, MAX);
        int gr = other_rand(MIN, MAX, &sm);

        if (i <= 9999) {
            samplesA[i] = g;
            samplesB[i] = gr;
        }
    }

    printf("\n=== Shannon Entropy ===\n");
    printf("Simple RNG: %.4f bits\n", shannon_entropy(samplesA, 10000));
    printf("Other RNG: %.4f bits\n", shannon_entropy(samplesB, 10000));

    printf("\n=== Bit Entropy ===\n");
    printf("Simple RNG:\n");
    bit_entropy(samplesA, 10000);
    printf("Other RNG:\n");
    bit_entropy(samplesB, 10000);

    Welford w;
    double data[] = { 12.0, 11.0, 14.0, 15.0, 16.0, 17.0, 8.0, 10.0 };
    int n = sizeof(data) / sizeof(data[0]);
    for (int i = 0; i < n; ++i) {
        w.add_sample_variable(data[i]);
    }

    float signal[16];
    float window[16];
    for (size_t i = 0; i < 16; ++i) {
        signal[i] = 1.0;
    }

    apply_blackman_harris(signal, 16);
}

int main(uint32_t argc, char** argv) {
  test_crypto();
  std::cout << "Hello World!\n";
  return 0;
}
