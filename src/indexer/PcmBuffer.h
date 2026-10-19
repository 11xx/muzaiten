#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <new>
#include <span>
#include <utility>

// One decoded track's f32 samples in a single contiguous block that the
// decoder appends to as ffmpeg's output arrives. The block grows with
// realloc instead of allocate-copy-free: glibc serves blocks this large with
// mmap and grows them with mremap, which moves page mappings rather than
// copying samples, so a growing decode never holds two copies of itself.
// Capacity reserved ahead of the samples costs address space only until it
// is written.
class PcmBuffer
{
public:
    PcmBuffer() = default;
    PcmBuffer(const PcmBuffer &) = delete;
    PcmBuffer &operator=(const PcmBuffer &) = delete;

    PcmBuffer(PcmBuffer &&other) noexcept
        : m_data(std::exchange(other.m_data, nullptr))
        , m_size(std::exchange(other.m_size, 0))
        , m_capacity(std::exchange(other.m_capacity, 0))
    {
    }

    PcmBuffer &operator=(PcmBuffer &&other) noexcept
    {
        if (this != &other) {
            std::free(m_data);
            m_data = std::exchange(other.m_data, nullptr);
            m_size = std::exchange(other.m_size, 0);
            m_capacity = std::exchange(other.m_capacity, 0);
        }
        return *this;
    }

    ~PcmBuffer() { std::free(m_data); }

    // Ensures room for `bytes` in total without growing again before then.
    void reserve(std::size_t bytes)
    {
        if (bytes > m_capacity) {
            reallocate(bytes);
        }
    }

    // Returns writable room for at least `bytes` past the current end; the
    // caller reports what it wrote with commit().
    char *appendSpace(std::size_t bytes)
    {
        const std::size_t needed = m_size + bytes;
        if (needed > m_capacity) {
            reallocate(std::max(needed, m_capacity + m_capacity / 2));
        }
        return static_cast<char *>(m_data) + m_size;
    }

    void commit(std::size_t bytes) { m_size += bytes; }

    char *bytes() { return static_cast<char *>(m_data); }
    std::size_t sizeBytes() const { return m_size; }
    std::size_t capacityBytes() const { return m_capacity; }

    // Whole samples only; a trailing partial sample is not part of the view.
    std::span<const float> samples() const
    {
        return {static_cast<const float *>(m_data), m_size / sizeof(float)};
    }

private:
    void reallocate(std::size_t capacity)
    {
        void *grown = std::realloc(m_data, capacity);
        if (grown == nullptr) {
            throw std::bad_alloc();
        }
        m_data = grown;
        m_capacity = capacity;
    }

    void *m_data = nullptr;
    std::size_t m_size = 0;
    std::size_t m_capacity = 0;
};
