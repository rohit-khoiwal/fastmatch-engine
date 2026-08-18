#pragma once

#include <atomic>
#include <cstddef>
#include <new>
#include <vector>

// Bounded lock-free multi-producer / single-consumer ring (Vyukov sequence-cell design).
// Capacity must be a power of two. Producers CAS the enqueue cursor; the single consumer
// owns the dequeue cursor, so TryPop needs no CAS retry loop in the common case.
template <typename T>
class CRingQueue
{
public:
    explicit CRingQueue(std::size_t nCapacity)
        : m_nMask(nCapacity - 1), m_vecCells(nCapacity)
    {
        for (std::size_t i = 0; i < nCapacity; ++i)
        {
            m_vecCells[i].m_nSeq.store(i, std::memory_order_relaxed);
        }
        m_nEnqueue.store(0, std::memory_order_relaxed);
        m_nDequeue.store(0, std::memory_order_relaxed);
    }

    CRingQueue(const CRingQueue&)            = delete;
    CRingQueue& operator=(const CRingQueue&) = delete;

    bool TryPush(const T& stItem)
    {
        std::size_t nPos = m_nEnqueue.load(std::memory_order_relaxed);
        for (;;)
        {
            tagCell&    stCell = m_vecCells[nPos & m_nMask];
            std::size_t nSeq   = stCell.m_nSeq.load(std::memory_order_acquire);
            const std::intptr_t nDiff =
                static_cast<std::intptr_t>(nSeq) - static_cast<std::intptr_t>(nPos);

            if (nDiff == 0)
            {
                if (m_nEnqueue.compare_exchange_weak(nPos, nPos + 1, std::memory_order_relaxed))
                {
                    stCell.m_stData = stItem;
                    stCell.m_nSeq.store(nPos + 1, std::memory_order_release);
                    return true;
                }
            }
            else if (nDiff < 0)
            {
                return false;  // full
            }
            else
            {
                nPos = m_nEnqueue.load(std::memory_order_relaxed);
            }
        }
    }

    bool TryPop(T& stOut)
    {
        const std::size_t nPos  = m_nDequeue.load(std::memory_order_relaxed);
        tagCell&          stCell = m_vecCells[nPos & m_nMask];
        const std::size_t nSeq  = stCell.m_nSeq.load(std::memory_order_acquire);

        if (static_cast<std::intptr_t>(nSeq) - static_cast<std::intptr_t>(nPos + 1) != 0)
        {
            return false;  // empty
        }

        m_nDequeue.store(nPos + 1, std::memory_order_relaxed);
        stOut = stCell.m_stData;
        stCell.m_nSeq.store(nPos + m_nMask + 1, std::memory_order_release);
        return true;
    }

private:
    static constexpr std::size_t kCacheLine = 64;

    struct tagCell
    {
        std::atomic<std::size_t> m_nSeq{0};
        T                        m_stData{};
    };

    const std::size_t                          m_nMask;
    std::vector<tagCell>                       m_vecCells;
    alignas(kCacheLine) std::atomic<std::size_t> m_nEnqueue{0};
    alignas(kCacheLine) std::atomic<std::size_t> m_nDequeue{0};
    char                                       m_arrPad[kCacheLine]{};
};
