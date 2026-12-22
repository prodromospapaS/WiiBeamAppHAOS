#include "bench.h"
#include "console.h"
#include "net.h"
#include "ui.h"
#include <SDL.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <fcntl.h>
#include <mbedtls/aes.h>
#include <mbedtls/sha1.h>
#include <memory>
#include <new>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __WIIU__
#include <coreinit/thread.h>
#endif

namespace {
constexpr size_t SECTOR = 0x8000;          // conversion works on disc sectors of this size
constexpr size_t MEMORY = 2 * 1024 * 1024; // per core: well beyond the CPU caches, like real disc data
constexpr size_t BLOCK = 2 * 1024 * 1024;  // same as downloads use
constexpr uint64_t SD_BYTES = 128 * 1024 * 1024;
constexpr double SECONDS = 3;
constexpr int CPU_TESTS = 5;
constexpr uint64_t CPU_STEPS = 100, SD_STEPS = 250; // share of the progress bar

struct AlignedDelete {
    void operator()(uint8_t *p) const { operator delete[](p, std::align_val_t{0x40}); }
};
using Buffer = std::unique_ptr<uint8_t[], AlignedDelete>;
Buffer buffer(size_t n) { // the SD card driver needs aligned memory to work at full speed
    Buffer b(static_cast<uint8_t *>(operator new[](n, std::align_val_t{0x40})));
    uint32_t x = 0x9E3779B9;
    for (size_t i = 0; i < n; i++) {
        x ^= x << 13, x ^= x >> 17, x ^= x << 5;
        b[i] = (uint8_t) x;
    }
    return b;
}

double seconds(Uint64 since) { return (double) (SDL_GetPerformanceCounter() - since) / SDL_GetPerformanceFrequency(); }

enum Step { Decrypt = 1, Encrypt = 2, Sha1 = 4, Convert = 8 };

struct Worker {
    int core, steps;
    std::atomic<bool> *stop;
    Buffer data = buffer(MEMORY);
    mbedtls_aes_context enc, dec;
    double rate = 0;
    bool failed = false;
    SDL_Thread *thread = nullptr;

    Worker(int core, int steps, std::atomic<bool> *stop) : core(core), steps(steps), stop(stop) {
        static const unsigned char key[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
        mbedtls_aes_init(&enc);
        mbedtls_aes_init(&dec);
        // Done here, before any thread starts, because the first call fills tables shared by all of them.
        failed = mbedtls_aes_setkey_enc(&enc, key, 128) || mbedtls_aes_setkey_dec(&dec, key, 128);
    }
    ~Worker() {
        if (thread) SDL_WaitThread(thread, nullptr);
        mbedtls_aes_free(&enc);
        mbedtls_aes_free(&dec);
    }
    Worker(const Worker &) = delete;

    void aes(int mode, uint8_t *p) {
        unsigned char iv[16]{};
        failed |= mbedtls_aes_crypt_cbc(mode == MBEDTLS_AES_ENCRYPT ? &enc : &dec, mode, SECTOR, iv, p, p) != 0;
    }
    void sha(const uint8_t *p) {
        unsigned char digest[20];
        failed |= mbedtls_sha1_ret(p, SECTOR, digest) != 0;
    }

    void loop() {
#ifdef __WIIU__
        // Below the interface, which would otherwise freeze: threads of equal priority do not take turns.
        OSSetThreadPriority(OSGetCurrentThread(), 20);
        OSSetThreadAffinity(OSGetCurrentThread(), 1u << core);
        OSYieldThread();
#endif
        const Uint64 began = SDL_GetPerformanceCounter();
        uint64_t bytes = 0;
        double took = 0;
        for (size_t at = 0; !failed && !*stop && (took = seconds(began)) < SECONDS; at = (at + SECTOR) % MEMORY) {
            uint8_t *p = data.get() + at;
            if (steps & Decrypt) aes(MBEDTLS_AES_DECRYPT, p);
            if (steps & Encrypt) aes(MBEDTLS_AES_ENCRYPT, p);
            if (steps & Sha1) sha(p);
            if (steps & Convert) {
                aes(MBEDTLS_AES_DECRYPT, p); // the disc's own encryption
                aes(MBEDTLS_AES_ENCRYPT, p); // the .nfs container
                sha(p);                      // the package's hash tree
                aes(MBEDTLS_AES_ENCRYPT, p); // the package
            }
            bytes += SECTOR;
        }
        took = seconds(began);
        if (took > 0) rate = bytes / took / 1e6;
    }
};

double cpu(const char *what, int steps, int cores, int index) {
    std::atomic<bool> stop{false};
    std::vector<std::unique_ptr<Worker>> workers; // destroyed, and so waited for, before `stop`
    static const int ORDER[] = {2, 0, 1};         // core 1 also draws the screen, so it comes last
    for (int i = 0; i < cores; i++) workers.push_back(std::make_unique<Worker>(ORDER[i], steps, &stop));
    const Uint64 began = SDL_GetPerformanceCounter();
    for (auto &w : workers) {
        w->thread = SDL_CreateThreadWithStackSize(
            +[](void *p) -> int {
                static_cast<Worker *>(p)->loop();
                return 0;
            },
            "bench", 128 * 1024, w.get());
        if (!w->thread) {
            stop = true;
            throw Error("The console is out of memory.");
        }
    }
    for (double t; (t = seconds(began)) < SECONDS;) {
        if (ui::cancelled()) {
            stop = true;
            throw Stopped{};
        }
        ui::report(what, index * CPU_STEPS + (uint64_t) (t / SECONDS * CPU_STEPS), CPU_TESTS * CPU_STEPS + 2 * SD_STEPS);
        SDL_Delay(100);
    }
    double rate = 0;
    for (auto &w : workers) {
        SDL_WaitThread(w->thread, nullptr);
        w->thread = nullptr;
        if (w->failed) throw Error("The encryption test failed.");
        rate += w->rate;
    }
    return rate;
}

struct TestFile {
    std::string path;
    int fd = -1;
    void open(int flags) {
        fd = ::open(path.c_str(), flags, 0666);
        if (fd < 0) throw Error("The test file could not be opened on the SD card.");
    }
    bool close() {
        bool ok = fd < 0 || ::close(fd) == 0;
        fd = -1;
        return ok;
    }
    ~TestFile() {
        close();
        unlink(path.c_str());
    }
};

double sd(TestFile &file, uint8_t *data, bool write) {
    const Uint64 began = SDL_GetPerformanceCounter();
    file.open(write ? O_WRONLY | O_CREAT | O_TRUNC : O_RDONLY);
    for (uint64_t done = 0; done < SD_BYTES; done += BLOCK) {
        if (ui::cancelled()) throw Stopped{};
        ui::report(write ? "Writing to the SD card" : "Reading from the SD card",
                   CPU_TESTS * CPU_STEPS + (write ? 0 : SD_STEPS) + done * SD_STEPS / SD_BYTES,
                   CPU_TESTS * CPU_STEPS + 2 * SD_STEPS);
        for (size_t at = 0; at < BLOCK;) { // a call may handle less than asked
            ssize_t n = write ? ::write(file.fd, data + at, BLOCK - at) : ::read(file.fd, data + at, BLOCK - at);
            if (n <= 0) throw Error(write ? "The SD card could not be written." : "The SD card could not be read.");
            at += (size_t) n;
        }
    }
    if (!file.close()) throw Error("The SD card could not be written."); // closing writes what is left
    return SD_BYTES / seconds(began) / 1e6;
}
} // namespace

namespace bench {
Result run(const std::string &folder) {
    if (console::freeSpace(folder) < 2 * SD_BYTES) throw Error("The test needs 256 MB of free space on the SD card.");
    Result r;
    r.decrypt = cpu("Decryption, one core", Decrypt, 1, 0);
    r.encrypt = cpu("Encryption, one core", Encrypt, 1, 1);
    r.sha1 = cpu("Hashing, one core", Sha1, 1, 2);
    r.convert1 = cpu("All conversion steps, one core", Convert, 1, 3);
    r.convert3 = cpu("All conversion steps, three cores", Convert, 3, 4);
    mkdir(folder.c_str(), 0777);
    TestFile file{folder + "/speedtest.tmp"};
    Buffer data = buffer(BLOCK);
    r.sdWrite = sd(file, data.get(), true);
    r.sdRead = sd(file, data.get(), false);
    return r;
}

double minutes(const Result &r, double bytes) {
    // The card reads and writes in turns, while the processor can work at the same time.
    const double card = 1 / r.sdRead + 1 / r.sdWrite, processor = 1 / r.convert3;
    return bytes / 1e6 * std::max(card, processor) / 60;
}
} // namespace bench
