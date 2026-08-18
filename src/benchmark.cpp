// fastmatch_bench - load generator. Reports throughput and end-to-end latency percentiles
// (producer enqueue -> matching thread finished processing the command).

#include <algorithm>
#include <chrono>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "../include/MatchingEngine.h"


namespace
{

struct tagConfig
{
    std::size_t m_nThreads = 4;
    std::size_t m_nSymbols = 8;
    std::size_t m_nOrders  = 1000000;
    std::size_t m_nRate    = 0;  // total orders/sec, 0 = submit as fast as possible
};

std::uint64_t Percentile(const std::vector<std::uint64_t>& vecSorted, double dPct)
{
    if (vecSorted.empty())
    {
        return 0;
    }
    std::size_t nIdx = static_cast<std::size_t>(dPct * static_cast<double>(vecSorted.size() - 1));
    return vecSorted[nIdx];
}

}  // namespace

int main(int argc, char** argv)
{
    tagConfig stCfg;
    for (int i = 1; i < argc - 1; ++i)
    {
        if (std::strcmp(argv[i], "--threads") == 0)
        {
            stCfg.m_nThreads = std::stoul(argv[++i]);
        }
        else if (std::strcmp(argv[i], "--symbols") == 0)
        {
            stCfg.m_nSymbols = std::stoul(argv[++i]);
        }
        else if (std::strcmp(argv[i], "--orders") == 0)
        {
            stCfg.m_nOrders = std::stoul(argv[++i]);
        }
        else if (std::strcmp(argv[i], "--rate") == 0)
        {
            stCfg.m_nRate = std::stoul(argv[++i]);
        }
    }
    if (stCfg.m_nThreads == 0 || stCfg.m_nSymbols == 0 || stCfg.m_nOrders == 0)
    {
        std::cerr << "threads, symbols and orders must all be > 0\n";
        return 1;
    }

    // Worst case every order rests, so size the pool for it.
    const std::size_t nBookCap = std::max<std::size_t>(1u << 16, stCfg.m_nOrders / stCfg.m_nSymbols + 1024);

    CMatchingEngine stEngine(nBookCap, 1u << 16);
    for (std::size_t i = 0; i < stCfg.m_nSymbols; ++i)
    {
        stEngine.AddSymbol("SYM" + std::to_string(i));
    }

    // Pre-generate every command so the timed section contains no RNG and no allocation.
    const std::size_t                    nPerThread = stCfg.m_nOrders / stCfg.m_nThreads;
    const std::size_t                    nTotal     = nPerThread * stCfg.m_nThreads;
    std::vector<std::uint64_t>           vecLatency(nTotal, 0);
    std::vector<std::vector<tagCommand>> vecWork(stCfg.m_nThreads);

    for (std::size_t t = 0; t < stCfg.m_nThreads; ++t)
    {
        std::mt19937_64 stRng(0x5EED0000ULL + t);
        vecWork[t].resize(nPerThread);
        for (std::size_t i = 0; i < nPerThread; ++i)
        {
            tagCommand& stCmd  = vecWork[t][i];
            const auto  nRoll  = stRng() % 100;
            stCmd.m_eType      = ECmdType::NEW;
            stCmd.m_nSymbolIdx = static_cast<std::uint32_t>(stRng() % stCfg.m_nSymbols);

            stCmd.m_stOrder.m_nId       = static_cast<OrderId>(t * nPerThread + i + 1);
            stCmd.m_stOrder.m_nClientId = static_cast<ClientId>(stRng() % 1000);
            stCmd.m_stOrder.m_eSide     = (stRng() & 1) ? ESide::BUY : ESide::SELL;
            stCmd.m_stOrder.m_eType =
                nRoll < 90 ? EOrderType::LIMIT : (nRoll < 95 ? EOrderType::IOC : EOrderType::MARKET);
            // Prices cluster in a narrow band so the book actually crosses and matches.
            stCmd.m_stOrder.m_nPrice     = (10000 + static_cast<Price>(stRng() % 200)) * kPriceScale / 100;
            stCmd.m_stOrder.m_nQty       = 1 + stRng() % 100;
            stCmd.m_pLatencyNs           = &vecLatency[t * nPerThread + i];
        }
    }

    // Unpaced runs measure saturation throughput, so the reported latency includes queueing
    // delay. Use --rate to hold the offered load below saturation and see service latency.
    const std::uint64_t nGapNs =
        stCfg.m_nRate == 0 ? 0 : 1000000000ULL * stCfg.m_nThreads / stCfg.m_nRate;

    std::cout << "config: threads=" << stCfg.m_nThreads << " symbols=" << stCfg.m_nSymbols
              << " orders=" << nTotal << " book_capacity=" << nBookCap
              << " rate=" << (stCfg.m_nRate == 0 ? std::string("unpaced")
                                                 : std::to_string(stCfg.m_nRate) + "/s")
              << "\n";

    stEngine.Start();

    const auto               tStart = std::chrono::steady_clock::now();
    std::vector<std::thread> vecProducers;
    vecProducers.reserve(stCfg.m_nThreads);
    for (std::size_t t = 0; t < stCfg.m_nThreads; ++t)
    {
        vecProducers.emplace_back(
            [&stEngine, &vecWork, t, nGapNs]()
            {
                const std::uint64_t nBase = NowNs();
                std::uint64_t       nSeq  = 0;
                for (tagCommand& stCmd : vecWork[t])
                {
                    if (nGapNs != 0)
                    {
                        const std::uint64_t nDue = nBase + nSeq * nGapNs;
                        while (NowNs() < nDue)
                        {
                            // busy wait: sleeping would add its own scheduling noise
                        }
                    }
                    ++nSeq;
                    stEngine.Submit(stCmd);
                }
            });
    }
    for (std::thread& stThread : vecProducers)
    {
        stThread.join();
    }

    while (stEngine.ProcessedCount() < nTotal)
    {
        std::this_thread::yield();
    }
    const auto tEnd = std::chrono::steady_clock::now();
    stEngine.Stop();

    const double dSeconds =
        std::chrono::duration_cast<std::chrono::duration<double>>(tEnd - tStart).count();

    std::sort(vecLatency.begin(), vecLatency.end());
    const double dMean =
        static_cast<double>(std::accumulate(vecLatency.begin(), vecLatency.end(), 0.0))
        / static_cast<double>(vecLatency.size());

    std::cout << std::fixed << std::setprecision(2);
    std::cout << "elapsed:        " << dSeconds << " s\n";
    std::cout << "throughput:     " << static_cast<double>(nTotal) / dSeconds << " orders/sec\n";
    std::cout << "trades:         " << stEngine.TradeCount() << "\n";
    std::cout << "latency mean:   " << dMean / 1000.0 << " us\n";
    std::cout << "latency p50:    " << Percentile(vecLatency, 0.50) / 1000.0 << " us\n";
    std::cout << "latency p75:    " << Percentile(vecLatency, 0.75) / 1000.0 << " us\n";
    std::cout << "latency p90:    " << Percentile(vecLatency, 0.90) / 1000.0 << " us\n";
    std::cout << "latency p99:    " << Percentile(vecLatency, 0.99) / 1000.0 << " us\n";
    std::cout << "latency max:    " << static_cast<double>(vecLatency.back()) / 1000.0 << " us\n";
    return 0;
}
