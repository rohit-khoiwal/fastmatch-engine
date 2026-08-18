#pragma once

#include <cstddef>
#include <functional>
#include <iosfwd>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

#include "Types.h"

// One symbol's book. Owned by exactly one matching thread, therefore lock free by construction.
class COrderBook
{
public:
    explicit COrderBook(std::string strSymbol, std::size_t nCapacity = 1u << 16);

    COrderBook(const COrderBook&)            = delete;
    COrderBook& operator=(const COrderBook&) = delete;

    // Matches stOrder against the opposite side, then rests the remainder if it is a LIMIT.
    // stOrder is taken by value: the book keeps its own copy in the pool.
    EStatus Add(tagOrder stOrder, std::vector<tagTrade>& vecTradesOut);

    EStatus Cancel(OrderId nOrderId);

    // Price change or quantity increase resets time priority (cancel + re-add, may trade).
    // Quantity decrease keeps the original position in the FIFO.
    EStatus Modify(OrderId nOrderId, Price nNewPrice, Qty nNewQty,
                   std::vector<tagTrade>& vecTradesOut);

    void GetTop(tagBookTop& stTopOut) const;
    void GetDepth(std::size_t nDepth, std::vector<tagLevelView>& vecBidsOut,
                  std::vector<tagLevelView>& vecAsksOut) const;

    void SaveSnapshot(std::ostream& os) const;
    EStatus LoadSnapshot(std::istream& is);

    const std::string& Symbol() const { return m_strSymbol; }
    std::size_t        ActiveOrders() const { return m_mapIndex.size(); }
    void               SetSymbolIdx(std::uint32_t nIdx) { m_nSymbolIdx = nIdx; }

private:
    struct tagLevel
    {
        Index m_nHead     = kNullIdx;
        Index m_nTail     = kNullIdx;
        Qty   m_nTotalQty = 0;
    };

    using MapBids = std::map<Price, tagLevel, std::greater<Price>>;
    using MapAsks = std::map<Price, tagLevel, std::less<Price>>;

    Index Alloc();
    void  Release(Index nIdx);

    void Rest(Index nIdx);
    void Unlink(Index nIdx);

    template <typename MapT>
    void MatchAgainst(MapT& mapBook, tagOrder& stIncoming, std::vector<tagTrade>& vecTradesOut);

    static bool Crosses(ESide eIncomingSide, EOrderType eType, Price nIncoming, Price nResting);

    std::string   m_strSymbol;
    std::uint32_t m_nSymbolIdx = 0;

    std::vector<tagOrder> m_vecPool;   // preallocated: no per-order heap allocation
    std::vector<Index>    m_vecFree;   // free-list of pool slots

    MapBids m_mapBids;
    MapAsks m_mapAsks;

    std::unordered_map<OrderId, Index> m_mapIndex;  // order id -> pool slot
};
