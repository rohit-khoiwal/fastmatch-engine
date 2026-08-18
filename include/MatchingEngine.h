#pragma once

#include <atomic>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "OrderBook.h"
#include "RingQueue.h"
#include "Types.h"

// Multi-symbol engine: many producer threads, one matching thread per symbol.
//
//   producers --TryPush--> [ring queue: SYM ] --TryPop--> [matching thread: SYM] -> book -> sinks
//
// A symbol's book is touched by its own thread only, so it needs no locks and the sequence of
// commands it sees is exactly the queue arrival order => matching is deterministic per symbol.
class CMatchingEngine
{
public:
    using FnTrade      = std::function<void(const tagTrade&, const std::string&)>;
    using FnMarketData = std::function<void(const tagBookTop&, const std::string&)>;
    using FnReject     = std::function<void(const tagCommand&, EStatus)>;

    explicit CMatchingEngine(std::size_t nBookCapacity = 1u << 16,
                             std::size_t nQueueCapacity = 1u << 16);
    ~CMatchingEngine();

    CMatchingEngine(const CMatchingEngine&)            = delete;
    CMatchingEngine& operator=(const CMatchingEngine&) = delete;

    // All symbols must be registered before Start(). Returns the symbol index.
    std::uint32_t AddSymbol(const std::string& strSymbol);
    bool          FindSymbol(const std::string& strSymbol, std::uint32_t& nIdxOut) const;
    const std::string& SymbolName(std::uint32_t nIdx) const { return m_vecSymbols[nIdx]; }
    std::size_t        SymbolCount() const { return m_vecSymbols.size(); }

    // Sinks must be installed before Start(): they are called from the matching threads.
    void SetTradeSink(FnTrade fn) { m_fnTrade = std::move(fn); }
    void SetMarketDataSink(FnMarketData fn) { m_fnMarketData = std::move(fn); }
    void SetRejectSink(FnReject fn) { m_fnReject = std::move(fn); }

    void Start();
    void Stop();

    // Validates, then hands the command to the symbol's queue. Callable from any thread.
    EStatus Submit(tagCommand& stCmd);

    // Same, but blocks until the matching thread has processed it (used by the CLI so its
    // output is fully deterministic).
    EStatus SubmitAndWait(tagCommand& stCmd);

    // Snapshot / recovery. Call while the engine is stopped.
    EStatus SaveSnapshot(const std::string& strSymbol, const std::string& strPath);
    EStatus LoadSnapshot(const std::string& strSymbol, const std::string& strPath);
    EStatus GetDepth(const std::string& strSymbol, std::size_t nDepth,
                     std::vector<tagLevelView>& vecBidsOut,
                     std::vector<tagLevelView>& vecAsksOut);

    std::uint64_t TradeCount() const { return m_nTradeCount.load(std::memory_order_relaxed); }
    std::uint64_t ProcessedCount() const { return m_nProcessed.load(std::memory_order_acquire); }

private:
    struct tagLane
    {
        explicit tagLane(std::string strSymbol, std::size_t nBookCap, std::size_t nQueueCap)
            : m_stBook(std::move(strSymbol), nBookCap), m_stQueue(nQueueCap)
        {
        }

        COrderBook             m_stBook;
        CRingQueue<tagCommand> m_stQueue;
        std::thread            m_stThread;
    };

    // Order ids must be globally unique, so the check spans symbols. Sharded to keep producers
    // from serialising on a single mutex.
    struct tagIdShard
    {
        std::mutex                  m_stMutex;
        std::unordered_set<OrderId> m_setIds;
    };

    static constexpr std::size_t kIdShards = 64;

    void    Run(std::uint32_t nSymbolIdx);
    EStatus Process(tagLane& stLane, const tagCommand& stCmd, std::vector<tagTrade>& vecTrades);
    EStatus Validate(const tagCommand& stCmd) const;
    bool    ClaimOrderId(OrderId nOrderId);

    std::vector<std::string>                      m_vecSymbols;
    std::unordered_map<std::string, std::uint32_t> m_mapSymbolIdx;
    std::vector<std::unique_ptr<tagLane>>         m_vecLanes;

    tagIdShard m_arrIdShards[kIdShards];

    FnTrade      m_fnTrade;
    FnMarketData m_fnMarketData;
    FnReject     m_fnReject;

    std::size_t                m_nBookCapacity;
    std::size_t                m_nQueueCapacity;
    std::atomic<bool>          m_bRunning{false};
    std::atomic<std::uint64_t> m_nTradeCount{0};
    std::atomic<std::uint64_t> m_nProcessed{0};
};
