#pragma once
// POSIX shared memory (/dev/shm) holding one object of type T, constructed in place by
// the creating process and attached by others. Pages are populated (and optionally
// locked) up front.
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cstdint>
#include <new>
#include <string>
#include <utility>

namespace cpeed::ipc {

template <class T>
class Shared {
public:
    static constexpr std::uint64_t kMagic = 0x43504545'44534D31ull;  // "CPEEDSM1"

    Shared() = default;
    ~Shared() { release(); }
    Shared(Shared&& o) noexcept { *this = std::move(o); }
    Shared& operator=(Shared&& o) noexcept {
        if (this != &o) {
            release();
            hdr_ = std::exchange(o.hdr_, nullptr);
            name_ = std::move(o.name_);
            owner_ = std::exchange(o.owner_, false);
        }
        return *this;
    }

    // Creates (replacing any previous segment of that name) and constructs T.
    static Shared create(const std::string& name) {
        Shared s;
        shm_unlink(name.c_str());
        const int fd = shm_open(name.c_str(), O_CREAT | O_EXCL | O_RDWR, 0600);
        if (fd < 0) return s;
        if (ftruncate(fd, sizeof(Header)) != 0) {
            ::close(fd);
            return s;
        }
        void* p = mmap(nullptr, sizeof(Header), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, 0);
        ::close(fd);
        if (p == MAP_FAILED) return s;
        s.hdr_ = new (p) Header{};
        s.hdr_->magic = kMagic;
        s.hdr_->size = sizeof(Header);
        s.name_ = name;
        s.owner_ = true;
        return s;
    }

    // Attaches to a segment created by another process (read-write: readers of a seqlock
    // or ring only load, but atomics need writable mappings on some platforms).
    static Shared open(const std::string& name) {
        Shared s;
        const int fd = shm_open(name.c_str(), O_RDWR, 0);
        if (fd < 0) return s;
        void* p = mmap(nullptr, sizeof(Header), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, 0);
        ::close(fd);
        if (p == MAP_FAILED) return s;
        auto* h = static_cast<Header*>(p);
        if (h->magic != kMagic || h->size != sizeof(Header)) {
            munmap(p, sizeof(Header));
            return s;
        }
        s.hdr_ = h;
        s.name_ = name;
        return s;
    }

    T* get() const { return hdr_ ? &hdr_->value : nullptr; }
    T* operator->() const { return get(); }
    explicit operator bool() const { return hdr_ != nullptr; }
    void lock() const { mlock(hdr_, sizeof(Header)); }

private:
    struct Header {
        std::uint64_t magic{};
        std::uint64_t size{};
        alignas(64) T value{};
    };
    void release() {
        if (hdr_) {
            if (owner_) {
                hdr_->~Header();
                shm_unlink(name_.c_str());
            }
            munmap(hdr_, sizeof(Header));
        }
        hdr_ = nullptr;
        owner_ = false;
    }
    Header* hdr_{nullptr};
    std::string name_;
    bool owner_{false};
};

}  // namespace cpeed::ipc
