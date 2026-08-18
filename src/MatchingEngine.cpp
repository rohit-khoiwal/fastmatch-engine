#include "../include/MatchingEngine.h"

#include <fstream>
#include <ostream>

CMatchingEngine::CMatchingEngine(std::size_t nBookCapacity, std::size_t nQueueCapacity)
    : m_nBookCapacity(nBookCapacity), m_nQueueCapacity(nQueueCapacity)
{
}

CMatchingEngine::~CMatchingEngine()
{
    Stop();
}

std::uint32_t CMatchingEngine::AddSymbol(const std::string& strSymbol)
{
    auto it = m_mapSymbolIdx.find(strSymbol);
    if (it != m_mapSymbolIdx.end())
    {
        return it->second;
    }

    const std::uint32_t nIdx = static_cast<std::uint32_t>(m_vecSymbols.size());
    m_vecSymbols.push_back(strSymbol);
    m_mapSymbolIdx[strSymbol] = nIdx;
    m_vecLanes.push_back(std::make_unique<tagLane>(strSymbol, m_nBookCapacity, m_nQueueCapacity));
    m_vecLanes.back()->m_stBook.SetSymbolIdx(nIdx);
    return nIdx;
}

bool CMatchingEngine::FindSymbol(const std::string& strSymbol, std::uint32_t& nIdxOut) const
{
    auto it = m_mapSymbolIdx.find(strSymbol);
    if (it == m_mapSymbolIdx.end())
    {
        return false;
    }
    nIdxOut = it->second;
    return true;
}

void CMatchingEngine::Start()
{
    if (m_bRunning.exchange(true))
    {
        return;
    }
    for (std::uint32_t i = 0; i < m_vecLanes.size(); ++i)
    {
        m_vecLanes[i]->m_stThread = std::thread(&CMatchingEngine::Run, this, i);
    }
}

void CMatchingEngine::Stop()
{
    if (!m_bRunning.exchange(false))
    {
        return;
    }
    for (auto& pLane : m_vecLanes)
    {
        if (pLane->m_stThread.joinable())
        {
            pLane->m_stThread.join();
        }
    }
}

bool CMatchingEngine::ClaimOrderId(OrderId nOrderId)
{
    tagIdShard&                 stShard = m_arrIdShards[nOrderId % kIdShards];
    std::lock_guard<std::mutex> stLock(stShard.m_stMutex);
    return stShard.m_setIds.insert(nOrderId).second;
}

EStatus CMatchingEngine::Validate(const tagCommand& stCmd) const
{
    if (stCmd.m_nSymbolIdx >= m_vecLanes.size())
    {
        return EStatus::UNKNOWN_SYMBOL;
    }

    if (stCmd.m_eType == ECmdType::NEW)
    {
        const tagOrder& stOrder = stCmd.m_stOrder;
        if (stOrder.m_eType != EOrderType::LIMIT && stOrder.m_eType != EOrderType::MARKET
            && stOrder.m_eType != EOrderType::IOC)
        {
            return EStatus::INVALID_ORDER_TYPE;
        }
        if (stOrder.m_nQty == 0)
        {
            return EStatus::INVALID_QUANTITY;
        }
        if (stOrder.m_eType != EOrderType::MARKET && stOrder.m_nPrice <= 0)
        {
            return EStatus::INVALID_PRICE;
        }
    }
    else if (stCmd.m_eType == ECmdType::MODIFY)
    {
        if (stCmd.m_nNewQty == 0)
        {
            return EStatus::INVALID_QUANTITY;
        }
        if (stCmd.m_nNewPrice <= 0)
        {
            return EStatus::INVALID_PRICE;
        }
    }

    return EStatus::OK;
}

EStatus CMatchingEngine::Submit(tagCommand& stCmd)
{
    const EStatus eStatus = Validate(stCmd);
    if (eStatus != EStatus::OK)
    {
        if (m_fnReject)
        {
            m_fnReject(stCmd, eStatus);
        }
        return eStatus;
    }

    if (stCmd.m_eType == ECmdType::NEW && !ClaimOrderId(stCmd.m_stOrder.m_nId))
    {
        if (m_fnReject)
        {
            m_fnReject(stCmd, EStatus::DUPLICATE_ORDER_ID);
        }
        return EStatus::DUPLICATE_ORDER_ID;
    }

    stCmd.m_nEnqueueNs = NowNs();
    if (stCmd.m_eType == ECmdType::NEW)
    {
        stCmd.m_stOrder.m_nTimestampNs = stCmd.m_nEnqueueNs;
        stCmd.m_stOrder.m_nRemaining   = stCmd.m_stOrder.m_nQty;
        stCmd.m_stOrder.m_nSymbolIdx   = stCmd.m_nSymbolIdx;
        if (stCmd.m_stOrder.m_eType == EOrderType::MARKET)
        {
            stCmd.m_stOrder.m_nPrice = 0;
        }
    }

    tagLane& stLane = *m_vecLanes[stCmd.m_nSymbolIdx];
    while (!stLane.m_stQueue.TryPush(stCmd))
    {
        if (!m_bRunning.load(std::memory_order_relaxed))
        {
            return EStatus::QUEUE_FULL;  // nobody is draining: refuse instead of spinning forever
        }
        std::this_thread::yield();
    }
    return EStatus::OK;
}

EStatus CMatchingEngine::SubmitAndWait(tagCommand& stCmd)
{
    std::atomic<bool> bDone{false};
    EStatus           eProcessed = EStatus::OK;
    stCmd.m_pDone                = &bDone;
    stCmd.m_pStatus              = &eProcessed;

    const EStatus eSubmit = Submit(stCmd);
    if (eSubmit != EStatus::OK)
    {
        return eSubmit;
    }

    while (!bDone.load(std::memory_order_acquire))
    {
        std::this_thread::yield();
    }
    return eProcessed;
}

void CMatchingEngine::Run(std::uint32_t nSymbolIdx)
{
    tagLane&              stLane = *m_vecLanes[nSymbolIdx];
    tagCommand            stCmd;
    std::vector<tagTrade> vecTrades;
    vecTrades.reserve(256);

    while (true)
    {
        if (!stLane.m_stQueue.TryPop(stCmd))
        {
            if (!m_bRunning.load(std::memory_order_acquire))
            {
                // Drain whatever producers left behind, then exit.
                if (!stLane.m_stQueue.TryPop(stCmd))
                {
                    break;
                }
            }
            else
            {
                std::this_thread::yield();
                continue;
            }
        }

        vecTrades.clear();
        const EStatus eStatus = Process(stLane, stCmd, vecTrades);

        m_nProcessed.fetch_add(1, std::memory_order_release);

        if (stCmd.m_pLatencyNs != nullptr)
        {
            *stCmd.m_pLatencyNs = NowNs() - stCmd.m_nEnqueueNs;
        }
        if (stCmd.m_pStatus != nullptr)
        {
            *stCmd.m_pStatus = eStatus;
        }
        if (stCmd.m_pDone != nullptr)
        {
            stCmd.m_pDone->store(true, std::memory_order_release);
        }
    }
}

EStatus CMatchingEngine::Process(tagLane& stLane, const tagCommand& stCmd,
                                 std::vector<tagTrade>& vecTrades)
{
    EStatus eStatus = EStatus::OK;

    switch (stCmd.m_eType)
    {
    case ECmdType::NEW:
        eStatus = stLane.m_stBook.Add(stCmd.m_stOrder, vecTrades);
        break;
    case ECmdType::CANCEL:
        eStatus = stLane.m_stBook.Cancel(stCmd.m_stOrder.m_nId);
        break;
    case ECmdType::MODIFY:
        eStatus = stLane.m_stBook.Modify(stCmd.m_stOrder.m_nId, stCmd.m_nNewPrice, stCmd.m_nNewQty,
                                         vecTrades);
        break;
    }

    if (eStatus != EStatus::OK)
    {
        if (m_fnReject)
        {
            m_fnReject(stCmd, eStatus);
        }
        return eStatus;
    }

    if (!vecTrades.empty())
    {
        m_nTradeCount.fetch_add(vecTrades.size(), std::memory_order_relaxed);
        if (m_fnTrade)
        {
            for (const tagTrade& stTrade : vecTrades)
            {
                m_fnTrade(stTrade, stLane.m_stBook.Symbol());
            }
        }
    }

    // Market data after every book change.
    if (m_fnMarketData)
    {
        tagBookTop stTop;
        stLane.m_stBook.GetTop(stTop);
        m_fnMarketData(stTop, stLane.m_stBook.Symbol());
    }

    return EStatus::OK;
}

EStatus CMatchingEngine::SaveSnapshot(const std::string& strSymbol, const std::string& strPath)
{
    std::uint32_t nIdx = 0;
    if (!FindSymbol(strSymbol, nIdx))
    {
        return EStatus::UNKNOWN_SYMBOL;
    }

    std::ofstream ofs(strPath);
    if (!ofs)
    {
        return EStatus::UNKNOWN_SYMBOL;
    }
    m_vecLanes[nIdx]->m_stBook.SaveSnapshot(ofs);
    return EStatus::OK;
}

EStatus CMatchingEngine::LoadSnapshot(const std::string& strSymbol, const std::string& strPath)
{
    std::uint32_t nIdx = 0;
    if (!FindSymbol(strSymbol, nIdx))
    {
        return EStatus::UNKNOWN_SYMBOL;
    }

    std::ifstream ifs(strPath);
    if (!ifs)
    {
        return EStatus::UNKNOWN_ORDER;
    }
    return m_vecLanes[nIdx]->m_stBook.LoadSnapshot(ifs);
}

EStatus CMatchingEngine::GetDepth(const std::string& strSymbol, std::size_t nDepth,
                                  std::vector<tagLevelView>& vecBidsOut,
                                  std::vector<tagLevelView>& vecAsksOut)
{
    std::uint32_t nIdx = 0;
    if (!FindSymbol(strSymbol, nIdx))
    {
        return EStatus::UNKNOWN_SYMBOL;
    }
    m_vecLanes[nIdx]->m_stBook.GetDepth(nDepth, vecBidsOut, vecAsksOut);
    return EStatus::OK;
}
