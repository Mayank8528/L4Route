#pragma once

#include <atomic>
#include <cstddef>
#include <memory>

namespace l4route::proxy {

/// Lock-free counting semaphore for global & per-listener connection permits.
class AsyncSemaphore {
public:
    explicit AsyncSemaphore(size_t max_permits)
        : max_permits_(max_permits), available_(max_permits) {}

    bool try_acquire() noexcept {
        size_t cur = available_.load(std::memory_order_acquire);
        while (cur > 0) {
            if (available_.compare_exchange_weak(cur, cur - 1,
                    std::memory_order_acq_rel, std::memory_order_acquire)) {
                return true;
            }
        }
        return false;
    }

    void release(size_t count = 1) noexcept {
        available_.fetch_add(count, std::memory_order_release);
    }

    size_t available_permits() const noexcept {
        return available_.load(std::memory_order_acquire);
    }

    size_t max_permits() const noexcept { return max_permits_; }

private:
    size_t max_permits_;
    std::atomic<size_t> available_;
};

class PermitGuard {
public:
    PermitGuard() = default;
    explicit PermitGuard(std::shared_ptr<AsyncSemaphore> sem) : sem_(std::move(sem)) {}

    PermitGuard(const PermitGuard&) = delete;
    PermitGuard& operator=(const PermitGuard&) = delete;

    PermitGuard(PermitGuard&& other) noexcept : sem_(std::move(other.sem_)) {
        other.sem_.reset();
    }
    PermitGuard& operator=(PermitGuard&& other) noexcept {
        if (this != &other) {
            release();
            sem_ = std::move(other.sem_);
            other.sem_.reset();
        }
        return *this;
    }

    ~PermitGuard() { release(); }

    void release() noexcept {
        if (sem_) {
            sem_->release(1);
            sem_.reset();
        }
    }

    void forget() noexcept { sem_.reset(); }

    explicit operator bool() const noexcept { return sem_ != nullptr; }

private:
    std::shared_ptr<AsyncSemaphore> sem_;
};

} // namespace l4route::proxy
