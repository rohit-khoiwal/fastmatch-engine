#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>

using Price    = std::int64_t;   // fixed point, price * kPriceScale
using Qty      = std::uint64_t;
using OrderId  = std::uint64_t;
using ClientId = std::uint32_t;
using Index    = std::int32_t;   // slot index inside COrderBook's order pool

constexpr Price kPriceScale = 10000;
constexpr Index kNullIdx    = -1;

enum class ESide : std::uint8_t
{
    BUY,
    SELL
};

enum class EOrderType : std::uint8_t
{
    LIMIT,
    MARKET,
    IOC
};

enum class ECmdType : std::uint8_t
{
    NEW,
    CANCEL,
    MODIFY
};

enum class EStatus : std::uint8_t
{
    OK,
    DUPLICATE_ORDER_ID,
    INVALID_PRICE,
    INVALID_QUANTITY,
    UNKNOWN_SYMBOL,
    INVALID_ORDER_TYPE,
    UNKNOWN_ORDER,
    BOOK_FULL,
    QUEUE_FULL
};

inline const char* StatusText(EStatus eStatus)
{
    switch (eStatus)
    {
    case EStatus::OK:                 return "OK";
    case EStatus::DUPLICATE_ORDER_ID: return "DUPLICATE_ORDER_ID";
    case EStatus::INVALID_PRICE:      return "INVALID_PRICE";
    case EStatus::INVALID_QUANTITY:   return "INVALID_QUANTITY";
    case EStatus::UNKNOWN_SYMBOL:     return "UNKNOWN_SYMBOL";
    case EStatus::INVALID_ORDER_TYPE: return "INVALID_ORDER_TYPE";
    case EStatus::UNKNOWN_ORDER:      return "UNKNOWN_ORDER";
    case EStatus::BOOK_FULL:          return "BOOK_FULL";
    case EStatus::QUEUE_FULL:         return "QUEUE_FULL";
    }
    return "UNKNOWN";
}

inline const char* SideText(ESide eSide)
{
    return eSide == ESide::BUY ? "BUY" : "SELL";
}

// Trivially copyable: lives in the book's pool and travels through the command queue by value.
struct tagOrder
{
    OrderId       m_nId          = 0;
    ClientId      m_nClientId    = 0;
    std::uint32_t m_nSymbolIdx   = 0;  // index into the engine's symbol table
    Price         m_nPrice       = 0;
    Qty           m_nQty         = 0;
    Qty           m_nRemaining   = 0;
    std::uint64_t m_nTimestampNs = 0;
    ESide         m_eSide        = ESide::BUY;
    EOrderType    m_eType        = EOrderType::LIMIT;
    Index         m_nNext        = kNullIdx;  // intrusive FIFO links inside a price level
    Index         m_nPrev        = kNullIdx;
};

struct tagTrade
{
    OrderId       m_nAggressorId     = 0;
    OrderId       m_nRestingId       = 0;
    ClientId      m_nAggressorClient = 0;
    ClientId      m_nRestingClient   = 0;
    Price         m_nPrice           = 0;
    Qty           m_nQty             = 0;
    std::uint64_t m_nTimestampNs     = 0;
    std::uint32_t m_nSymbolIdx       = 0;
};

// Top of book, published after every book change.
struct tagBookTop
{
    std::uint32_t m_nSymbolIdx = 0;
    Price         m_nBidPrice  = 0;
    Qty           m_nBidQty    = 0;
    Price         m_nAskPrice  = 0;
    Qty           m_nAskQty    = 0;
};

// One price level as seen by a reader (CLI, tests): the book keeps its own internal form.
struct tagLevelView
{
    Price m_nPrice = 0;
    Qty   m_nQty   = 0;
};

struct tagCommand
{
    ECmdType           m_eType      = ECmdType::NEW;
    std::uint32_t      m_nSymbolIdx = 0;
    tagOrder           m_stOrder;
    Price              m_nNewPrice  = 0;   // MODIFY only
    Qty                m_nNewQty    = 0;   // MODIFY only
    std::atomic<bool>* m_pDone      = nullptr;  // non-null => synchronous submit
    EStatus*           m_pStatus    = nullptr;  // filled by the matching thread when m_pDone is set
    std::uint64_t*     m_pLatencyNs = nullptr;  // benchmark slot: enqueue -> processed, in ns
    std::uint64_t      m_nEnqueueNs = 0;
};

// "1005000" -> "100.5000". Integer only: no float anywhere on the price path.
inline std::string FormatPrice(Price nPrice)
{
    const bool  bNeg  = nPrice < 0;
    const Price nAbs  = bNeg ? -nPrice : nPrice;
    std::string strFrac = std::to_string(nAbs % kPriceScale);
    strFrac.insert(0, 4 - strFrac.size(), '0');
    return (bNeg ? "-" : "") + std::to_string(nAbs / kPriceScale) + "." + strFrac;
}

// "100.5" -> 1005000. Returns false on garbage or overflow-ish input.
inline bool ParsePrice(const std::string& strText, Price& nOut)
{
    if (strText.empty())
    {
        return false;
    }

    std::size_t i     = 0;
    bool        bNeg  = false;
    if (strText[i] == '-' || strText[i] == '+')
    {
        bNeg = strText[i] == '-';
        ++i;
    }

    Price nWhole = 0;
    bool  bDigit = false;
    for (; i < strText.size() && strText[i] != '.'; ++i)
    {
        if (strText[i] < '0' || strText[i] > '9')
        {
            return false;
        }
        nWhole = nWhole * 10 + (strText[i] - '0');
        bDigit = true;
        if (nWhole > 1000000000LL)
        {
            return false;
        }
    }

    Price nFrac  = 0;
    Price nScale = kPriceScale;
    if (i < strText.size() && strText[i] == '.')
    {
        for (++i; i < strText.size(); ++i)
        {
            if (strText[i] < '0' || strText[i] > '9')
            {
                return false;
            }
            bDigit = true;
            if (nScale > 1)
            {
                nScale /= 10;
                nFrac = nFrac * 10 + (strText[i] - '0');
            }
        }
        nFrac *= nScale;
    }

    if (!bDigit)
    {
        return false;
    }

    nOut = (nWhole * kPriceScale + nFrac) * (bNeg ? -1 : 1);
    return true;
}

inline std::uint64_t NowNs()
{
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}
