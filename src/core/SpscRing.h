#pragma once
#include <atomic>
#include <stddef.h>
#include <stdint.h>

// Single-producer single-consumer ring over storage the caller owns (PSRAM on
// the board, a plain array on the host). Lock-free: one task pushes, one task
// pops, no critical section. Capacity must be a power of two; all of it is
// usable.
template <typename T>
class SpscRing {
public:
    // false: cap is not a power of two.
    bool init(T* storage, size_t cap)
    {
        if (!storage || cap == 0 || (cap & (cap - 1)) != 0) return false;
        // _buf last: a producer that is already calling push() (it is refused
        // until now) must not see the storage before the indices are reset.
        _head.store(0, std::memory_order_relaxed);
        _tail.store(0, std::memory_order_relaxed);
        _peak = 0;
        _mask = cap - 1;
        _buf = storage;
        return true;
    }

    // Producer. false = full, nothing written.
    bool push(const T& v)
    {
        const uint32_t h = _head.load(std::memory_order_relaxed);
        const uint32_t used = h - _tail.load(std::memory_order_acquire);
        if (!_buf || used > _mask) return false;
        _buf[h & _mask] = v;
        _head.store(h + 1, std::memory_order_release);
        if (used + 1 > _peak) _peak = used + 1;
        return true;
    }

    // Consumer. nullptr = empty. The pointer is good until pop().
    const T* peek() const
    {
        const uint32_t t = _tail.load(std::memory_order_relaxed);
        if (!_buf || t == _head.load(std::memory_order_acquire)) return nullptr;
        return &_buf[t & _mask];
    }

    bool pop(T& out)
    {
        const T* p = peek();
        if (!p) return false;
        out = *p;
        _tail.store(_tail.load(std::memory_order_relaxed) + 1, std::memory_order_release);
        return true;
    }

    size_t size() const
    {
        return (size_t)(_head.load(std::memory_order_acquire) - _tail.load(std::memory_order_acquire));
    }
    size_t capacity() const { return _buf ? (size_t)_mask + 1 : 0; }
    // High-water mark, written by the producer.
    uint32_t peak() const { return _peak; }

private:
    T*       _buf = nullptr;
    uint32_t _mask = 0;
    std::atomic<uint32_t> _head{0};
    std::atomic<uint32_t> _tail{0};
    uint32_t _peak = 0;
};
