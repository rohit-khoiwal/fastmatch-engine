#include "../include/OrderBook.h"

#include <algorithm>
#include <istream>
#include <ostream>
#include <sstream>
#include <utility>

COrderBook::COrderBook(std::string strSymbol, std::size_t nCapacity)
    : m_strSymbol(std::move(strSymbol))
{
    m_vecPool.resize(nCapacity);
    m_vecFree.reserve(nCapacity);
    for (std::size_t i = nCapacity; i > 0; --i)
    {
        m_vecFree.push_back(static_cast<Index>(i - 1));
    }
    m_mapIndex.reserve(nCapacity / 2);
}

Index COrderBook::Alloc()
{
    if (m_vecFree.empty())
    {
        return kNullIdx;
    }
    const Index nIdx = m_vecFree.back();
    m_vecFree.pop_back();
    return nIdx;
}

void COrderBook::Release(Index nIdx)
{
    m_vecFree.push_back(nIdx);
}

bool COrderBook::Crosses(ESide eIncomingSide, EOrderType eType, Price nIncoming, Price nResting)
{
    if (eType == EOrderType::MARKET)
    {
        return true;
    }
    return eIncomingSide == ESide::BUY ? nIncoming >= nResting : nIncoming <= nResting;
}

void COrderBook::Rest(Index nIdx)
{
    tagOrder& stOrder = m_vecPool[nIdx];
    stOrder.m_nNext   = kNullIdx;

    auto AppendTo = [&](tagLevel& stLevel)
    {
        stOrder.m_nPrev = stLevel.m_nTail;
        if (stLevel.m_nTail == kNullIdx)
        {
            stLevel.m_nHead = nIdx;
        }
        else
        {
            m_vecPool[stLevel.m_nTail].m_nNext = nIdx;
        }
        stLevel.m_nTail = nIdx;
        stLevel.m_nTotalQty += stOrder.m_nRemaining;
    };

    if (stOrder.m_eSide == ESide::BUY)
    {
        AppendTo(m_mapBids[stOrder.m_nPrice]);
    }
    else
    {
        AppendTo(m_mapAsks[stOrder.m_nPrice]);
    }

    m_mapIndex[stOrder.m_nId] = nIdx;
}

void COrderBook::Unlink(Index nIdx)
{
    tagOrder& stOrder = m_vecPool[nIdx];

    auto Detach = [&](auto& mapBook)
    {
        auto it = mapBook.find(stOrder.m_nPrice);
        if (it == mapBook.end())
        {
            return;
        }
        tagLevel& stLevel = it->second;

        if (stOrder.m_nPrev == kNullIdx)
        {
            stLevel.m_nHead = stOrder.m_nNext;
        }
        else
        {
            m_vecPool[stOrder.m_nPrev].m_nNext = stOrder.m_nNext;
        }

        if (stOrder.m_nNext == kNullIdx)
        {
            stLevel.m_nTail = stOrder.m_nPrev;
        }
        else
        {
            m_vecPool[stOrder.m_nNext].m_nPrev = stOrder.m_nPrev;
        }

        stLevel.m_nTotalQty -= stOrder.m_nRemaining;
        if (stLevel.m_nHead == kNullIdx)
        {
            mapBook.erase(it);
        }
    };

    if (stOrder.m_eSide == ESide::BUY)
    {
        Detach(m_mapBids);
    }
    else
    {
        Detach(m_mapAsks);
    }

    stOrder.m_nNext = kNullIdx;
    stOrder.m_nPrev = kNullIdx;
}

template <typename MapT>
void COrderBook::MatchAgainst(MapT& mapBook, tagOrder& stIncoming,
                              std::vector<tagTrade>& vecTradesOut)
{
    auto it = mapBook.begin();
    while (it != mapBook.end() && stIncoming.m_nRemaining > 0)
    {
        if (!Crosses(stIncoming.m_eSide, stIncoming.m_eType, stIncoming.m_nPrice, it->first))
        {
            break;
        }

        tagLevel& stLevel = it->second;
        Index     nIdx    = stLevel.m_nHead;

        while (nIdx != kNullIdx && stIncoming.m_nRemaining > 0)
        {
            tagOrder&   stResting = m_vecPool[nIdx];
            const Index nNext     = stResting.m_nNext;

            // Self-trade prevention: skip our own resting order and keep matching deeper.
            if (stResting.m_nClientId == stIncoming.m_nClientId)
            {
                nIdx = nNext;
                continue;
            }

            const Qty nFill = std::min(stIncoming.m_nRemaining, stResting.m_nRemaining);
            stIncoming.m_nRemaining -= nFill;
            stResting.m_nRemaining -= nFill;
            stLevel.m_nTotalQty -= nFill;

            tagTrade stTrade;
            stTrade.m_nAggressorId     = stIncoming.m_nId;
            stTrade.m_nRestingId       = stResting.m_nId;
            stTrade.m_nAggressorClient = stIncoming.m_nClientId;
            stTrade.m_nRestingClient   = stResting.m_nClientId;
            stTrade.m_nPrice           = stResting.m_nPrice;  // trade at the resting price
            stTrade.m_nQty             = nFill;
            stTrade.m_nTimestampNs     = NowNs();
            stTrade.m_nSymbolIdx       = m_nSymbolIdx;
            vecTradesOut.push_back(stTrade);

            if (stResting.m_nRemaining == 0)
            {
                // Detach in place: we already hold the level, no map lookup needed.
                if (stResting.m_nPrev == kNullIdx)
                {
                    stLevel.m_nHead = nNext;
                }
                else
                {
                    m_vecPool[stResting.m_nPrev].m_nNext = nNext;
                }

                if (nNext == kNullIdx)
                {
                    stLevel.m_nTail = stResting.m_nPrev;
                }
                else
                {
                    m_vecPool[nNext].m_nPrev = stResting.m_nPrev;
                }

                m_mapIndex.erase(stResting.m_nId);
                Release(nIdx);
            }

            nIdx = nNext;
        }

        it = stLevel.m_nHead == kNullIdx ? mapBook.erase(it) : std::next(it);
    }
}

EStatus COrderBook::Add(tagOrder stOrder, std::vector<tagTrade>& vecTradesOut)
{
    if (stOrder.m_nRemaining == 0)
    {
        return EStatus::INVALID_QUANTITY;
    }
    if (m_mapIndex.find(stOrder.m_nId) != m_mapIndex.end())
    {
        return EStatus::DUPLICATE_ORDER_ID;
    }

    if (stOrder.m_eSide == ESide::BUY)
    {
        MatchAgainst(m_mapAsks, stOrder, vecTradesOut);
    }
    else
    {
        MatchAgainst(m_mapBids, stOrder, vecTradesOut);
    }

    // MARKET and IOC never rest: whatever is left is cancelled.
    if (stOrder.m_nRemaining == 0 || stOrder.m_eType != EOrderType::LIMIT)
    {
        return EStatus::OK;
    }

    const Index nIdx = Alloc();
    if (nIdx == kNullIdx)
    {
        return EStatus::BOOK_FULL;
    }
    m_vecPool[nIdx] = stOrder;
    Rest(nIdx);
    return EStatus::OK;
}

EStatus COrderBook::Cancel(OrderId nOrderId)
{
    auto it = m_mapIndex.find(nOrderId);
    if (it == m_mapIndex.end())
    {
        return EStatus::UNKNOWN_ORDER;  // already filled or never existed
    }

    const Index nIdx = it->second;
    m_mapIndex.erase(it);
    Unlink(nIdx);
    Release(nIdx);
    return EStatus::OK;
}

EStatus COrderBook::Modify(OrderId nOrderId, Price nNewPrice, Qty nNewQty,
                           std::vector<tagTrade>& vecTradesOut)
{
    auto it = m_mapIndex.find(nOrderId);
    if (it == m_mapIndex.end())
    {
        return EStatus::UNKNOWN_ORDER;
    }
    if (nNewQty == 0)
    {
        return EStatus::INVALID_QUANTITY;
    }
    if (nNewPrice <= 0)
    {
        return EStatus::INVALID_PRICE;
    }

    const Index nIdx    = it->second;
    tagOrder    stOrder = m_vecPool[nIdx];
    const Qty   nFilled = stOrder.m_nQty - stOrder.m_nRemaining;

    // Quantity decrease at the same price keeps the original time priority.
    if (nNewPrice == stOrder.m_nPrice && nNewQty <= stOrder.m_nQty)
    {
        if (nNewQty <= nFilled)
        {
            m_mapIndex.erase(it);
            Unlink(nIdx);
            Release(nIdx);
            return EStatus::OK;
        }

        const Qty nNewRemaining = nNewQty - nFilled;
        auto&     stLevel       = stOrder.m_eSide == ESide::BUY ? m_mapBids[stOrder.m_nPrice]
                                                                : m_mapAsks[stOrder.m_nPrice];
        stLevel.m_nTotalQty -= (m_vecPool[nIdx].m_nRemaining - nNewRemaining);
        m_vecPool[nIdx].m_nQty       = nNewQty;
        m_vecPool[nIdx].m_nRemaining = nNewRemaining;
        return EStatus::OK;
    }

    // Price change or quantity increase: lose priority, re-enter the book as a fresh order.
    m_mapIndex.erase(it);
    Unlink(nIdx);
    Release(nIdx);

    if (nNewQty <= nFilled)
    {
        return EStatus::OK;
    }

    stOrder.m_nPrice       = nNewPrice;
    stOrder.m_nQty         = nNewQty;
    stOrder.m_nRemaining   = nNewQty - nFilled;
    stOrder.m_nTimestampNs = NowNs();
    return Add(stOrder, vecTradesOut);
}

void COrderBook::GetTop(tagBookTop& stTopOut) const
{
    stTopOut.m_nSymbolIdx = m_nSymbolIdx;
    stTopOut.m_nBidPrice  = 0;
    stTopOut.m_nBidQty    = 0;
    stTopOut.m_nAskPrice  = 0;
    stTopOut.m_nAskQty    = 0;

    if (!m_mapBids.empty())
    {
        stTopOut.m_nBidPrice = m_mapBids.begin()->first;
        stTopOut.m_nBidQty   = m_mapBids.begin()->second.m_nTotalQty;
    }
    if (!m_mapAsks.empty())
    {
        stTopOut.m_nAskPrice = m_mapAsks.begin()->first;
        stTopOut.m_nAskQty   = m_mapAsks.begin()->second.m_nTotalQty;
    }
}

void COrderBook::GetDepth(std::size_t nDepth, std::vector<tagLevelView>& vecBidsOut,
                          std::vector<tagLevelView>& vecAsksOut) const
{
    vecBidsOut.clear();
    vecAsksOut.clear();

    for (auto it = m_mapAsks.begin(); it != m_mapAsks.end() && vecAsksOut.size() < nDepth; ++it)
    {
        vecAsksOut.push_back({it->first, it->second.m_nTotalQty});
    }
    for (auto it = m_mapBids.begin(); it != m_mapBids.end() && vecBidsOut.size() < nDepth; ++it)
    {
        vecBidsOut.push_back({it->first, it->second.m_nTotalQty});
    }
}

void COrderBook::SaveSnapshot(std::ostream& os) const
{
    std::vector<const tagOrder*> vecOrders;
    vecOrders.reserve(m_mapIndex.size());
    for (const auto& [nId, nIdx] : m_mapIndex)
    {
        vecOrders.push_back(&m_vecPool[nIdx]);
    }

    // Ascending timestamp: replaying in this order rebuilds the exact FIFO of every level.
    std::sort(vecOrders.begin(), vecOrders.end(),
              [](const tagOrder* a, const tagOrder* b)
              {
                  return a->m_nTimestampNs != b->m_nTimestampNs
                             ? a->m_nTimestampNs < b->m_nTimestampNs
                             : a->m_nId < b->m_nId;
              });

    os << "SYMBOL " << m_strSymbol << "\n";
    for (const tagOrder* pOrder : vecOrders)
    {
        os << "ORDER " << pOrder->m_nId << " " << pOrder->m_nClientId << " "
           << (pOrder->m_eSide == ESide::BUY ? 'B' : 'S') << " " << FormatPrice(pOrder->m_nPrice)
           << " " << pOrder->m_nQty << " " << pOrder->m_nRemaining << " " << pOrder->m_nTimestampNs
           << "\n";
    }
    os << "END\n";
}

EStatus COrderBook::LoadSnapshot(std::istream& is)
{
    m_mapBids.clear();
    m_mapAsks.clear();
    m_mapIndex.clear();
    m_vecFree.clear();
    for (std::size_t i = m_vecPool.size(); i > 0; --i)
    {
        m_vecFree.push_back(static_cast<Index>(i - 1));
    }

    std::string strLine;
    while (std::getline(is, strLine))
    {
        std::istringstream iss(strLine);
        std::string        strTag;
        if (!(iss >> strTag) || strTag == "SYMBOL")
        {
            continue;
        }
        if (strTag == "END")
        {
            break;
        }
        if (strTag != "ORDER")
        {
            return EStatus::INVALID_ORDER_TYPE;
        }

        tagOrder    stOrder;
        std::string strSide;
        std::string strPrice;
        if (!(iss >> stOrder.m_nId >> stOrder.m_nClientId >> strSide >> strPrice >> stOrder.m_nQty
              >> stOrder.m_nRemaining >> stOrder.m_nTimestampNs))
        {
            return EStatus::INVALID_ORDER_TYPE;
        }
        if (!ParsePrice(strPrice, stOrder.m_nPrice) || stOrder.m_nPrice <= 0)
        {
            return EStatus::INVALID_PRICE;
        }
        if (stOrder.m_nRemaining == 0 || stOrder.m_nRemaining > stOrder.m_nQty)
        {
            return EStatus::INVALID_QUANTITY;
        }

        stOrder.m_eSide      = strSide == "B" ? ESide::BUY : ESide::SELL;
        stOrder.m_eType      = EOrderType::LIMIT;
        stOrder.m_nSymbolIdx = m_nSymbolIdx;

        const Index nIdx = Alloc();
        if (nIdx == kNullIdx)
        {
            return EStatus::BOOK_FULL;
        }
        m_vecPool[nIdx] = stOrder;
        Rest(nIdx);
    }

    return EStatus::OK;
}
