// Unit tests: no framework, just a CHECK macro and a non-zero exit on failure.

#include <cstdio>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "../include/MatchingEngine.h"

namespace
{

int g_nFailures = 0;
int g_nChecks   = 0;

#define CHECK(expr)                                                                      \
    do                                                                                   \
    {                                                                                    \
        ++g_nChecks;                                                                     \
        if (!(expr))                                                                     \
        {                                                                                \
            ++g_nFailures;                                                               \
            std::cout << "FAIL " << __FILE__ << ":" << __LINE__ << "  " << #expr << "\n"; \
        }                                                                                \
    } while (false)

Price Px(double dPrice)
{
    return static_cast<Price>(dPrice * static_cast<double>(kPriceScale) + 0.5);
}

tagOrder MakeOrder(OrderId nId, ClientId nClient, ESide eSide, EOrderType eType, Price nPrice,
                   Qty nQty)
{
    static std::atomic<std::uint64_t> nSeq{1};
    tagOrder                          stOrder;
    stOrder.m_nId          = nId;
    stOrder.m_nClientId    = nClient;
    stOrder.m_eSide        = eSide;
    stOrder.m_eType        = eType;
    stOrder.m_nPrice       = eType == EOrderType::MARKET ? 0 : nPrice;
    stOrder.m_nQty         = nQty;
    stOrder.m_nRemaining   = nQty;
    stOrder.m_nTimestampNs = nSeq++;
    return stOrder;
}

// Depth rendered as text, so two books can be compared in one CHECK.
std::string DepthText(const COrderBook& stBook)
{
    std::vector<tagLevelView> vecBids;
    std::vector<tagLevelView> vecAsks;
    stBook.GetDepth(10, vecBids, vecAsks);

    std::ostringstream oss;
    for (const tagLevelView& stLevel : vecAsks)
    {
        oss << "ASK " << FormatPrice(stLevel.m_nPrice) << " " << stLevel.m_nQty << "\n";
    }
    for (const tagLevelView& stLevel : vecBids)
    {
        oss << "BID " << FormatPrice(stLevel.m_nPrice) << " " << stLevel.m_nQty << "\n";
    }
    return oss.str();
}

// ---------------------------------------------------------------- matching

void TestTimePriority()
{
    COrderBook            stBook("AAPL");
    std::vector<tagTrade> vecTrades;

    stBook.Add(MakeOrder(1, 1, ESide::BUY, EOrderType::LIMIT, Px(100), 10), vecTrades);
    stBook.Add(MakeOrder(2, 2, ESide::BUY, EOrderType::LIMIT, Px(100), 10), vecTrades);
    vecTrades.clear();

    stBook.Add(MakeOrder(3, 3, ESide::SELL, EOrderType::LIMIT, Px(100), 10), vecTrades);
    CHECK(vecTrades.size() == 1);
    CHECK(vecTrades[0].m_nRestingId == 1);  // earlier order first
    CHECK(vecTrades[0].m_nQty == 10);
}

void TestPricePriority()
{
    COrderBook            stBook("AAPL");
    std::vector<tagTrade> vecTrades;

    stBook.Add(MakeOrder(1, 1, ESide::BUY, EOrderType::LIMIT, Px(100), 10), vecTrades);
    stBook.Add(MakeOrder(2, 2, ESide::BUY, EOrderType::LIMIT, Px(101), 10), vecTrades);
    vecTrades.clear();

    stBook.Add(MakeOrder(3, 3, ESide::SELL, EOrderType::LIMIT, Px(99), 15), vecTrades);
    CHECK(vecTrades.size() == 2);
    CHECK(vecTrades[0].m_nRestingId == 2);      // higher bid first
    CHECK(vecTrades[0].m_nPrice == Px(101));    // trade at the resting price
    CHECK(vecTrades[1].m_nRestingId == 1);
    CHECK(vecTrades[1].m_nPrice == Px(100));
    CHECK(vecTrades[1].m_nQty == 5);
}

void TestAskSidePriority()
{
    COrderBook            stBook("AAPL");
    std::vector<tagTrade> vecTrades;

    stBook.Add(MakeOrder(1, 1, ESide::SELL, EOrderType::LIMIT, Px(101), 10), vecTrades);
    stBook.Add(MakeOrder(2, 2, ESide::SELL, EOrderType::LIMIT, Px(100), 10), vecTrades);
    vecTrades.clear();

    stBook.Add(MakeOrder(3, 3, ESide::BUY, EOrderType::LIMIT, Px(101), 12), vecTrades);
    CHECK(vecTrades.size() == 2);
    CHECK(vecTrades[0].m_nRestingId == 2);    // lower ask first
    CHECK(vecTrades[0].m_nPrice == Px(100));
    CHECK(vecTrades[1].m_nQty == 2);
}

void TestPartialFillRests()
{
    COrderBook            stBook("AAPL");
    std::vector<tagTrade> vecTrades;

    stBook.Add(MakeOrder(1, 1, ESide::SELL, EOrderType::LIMIT, Px(100), 40), vecTrades);
    vecTrades.clear();

    stBook.Add(MakeOrder(2, 2, ESide::BUY, EOrderType::LIMIT, Px(100), 100), vecTrades);
    CHECK(vecTrades.size() == 1);
    CHECK(vecTrades[0].m_nQty == 40);

    tagBookTop stTop;
    stBook.GetTop(stTop);
    CHECK(stTop.m_nBidPrice == Px(100));
    CHECK(stTop.m_nBidQty == 60);  // remainder rests
    CHECK(stTop.m_nAskQty == 0);
}

void TestNoCrossNoTrade()
{
    COrderBook            stBook("AAPL");
    std::vector<tagTrade> vecTrades;

    stBook.Add(MakeOrder(1, 1, ESide::SELL, EOrderType::LIMIT, Px(101), 10), vecTrades);
    stBook.Add(MakeOrder(2, 2, ESide::BUY, EOrderType::LIMIT, Px(100), 10), vecTrades);
    CHECK(vecTrades.empty());
    CHECK(stBook.ActiveOrders() == 2);
}

void TestMarketOrder()
{
    COrderBook            stBook("AAPL");
    std::vector<tagTrade> vecTrades;

    stBook.Add(MakeOrder(1, 1, ESide::SELL, EOrderType::LIMIT, Px(100), 10), vecTrades);
    stBook.Add(MakeOrder(2, 1, ESide::SELL, EOrderType::LIMIT, Px(105), 10), vecTrades);
    vecTrades.clear();

    // Market buy sweeps both levels regardless of price, remainder is dropped.
    stBook.Add(MakeOrder(3, 2, ESide::BUY, EOrderType::MARKET, 0, 50), vecTrades);
    CHECK(vecTrades.size() == 2);
    CHECK(vecTrades[0].m_nPrice == Px(100));
    CHECK(vecTrades[1].m_nPrice == Px(105));
    CHECK(stBook.ActiveOrders() == 0);  // nothing rested

    // Market order against an empty book: no trade, nothing left behind.
    vecTrades.clear();
    CHECK(stBook.Add(MakeOrder(4, 2, ESide::BUY, EOrderType::MARKET, 0, 10), vecTrades)
          == EStatus::OK);
    CHECK(vecTrades.empty());
    CHECK(stBook.ActiveOrders() == 0);
}

void TestIocOrder()
{
    COrderBook            stBook("AAPL");
    std::vector<tagTrade> vecTrades;

    stBook.Add(MakeOrder(1, 1, ESide::SELL, EOrderType::LIMIT, Px(100), 10), vecTrades);
    vecTrades.clear();

    stBook.Add(MakeOrder(2, 2, ESide::BUY, EOrderType::IOC, Px(100), 25), vecTrades);
    CHECK(vecTrades.size() == 1);
    CHECK(vecTrades[0].m_nQty == 10);
    CHECK(stBook.ActiveOrders() == 0);  // the other 15 is cancelled, never rests
}

void TestSelfTradePrevention()
{
    COrderBook            stBook("AAPL");
    std::vector<tagTrade> vecTrades;

    stBook.Add(MakeOrder(1, 7, ESide::BUY, EOrderType::LIMIT, Px(100), 10), vecTrades);
    stBook.Add(MakeOrder(2, 8, ESide::BUY, EOrderType::LIMIT, Px(100), 10), vecTrades);
    vecTrades.clear();

    // Client 7 sells into a level where its own order sits first: skip it, fill client 8.
    stBook.Add(MakeOrder(3, 7, ESide::SELL, EOrderType::LIMIT, Px(100), 15), vecTrades);
    CHECK(vecTrades.size() == 1);
    CHECK(vecTrades[0].m_nRestingId == 2);
    CHECK(vecTrades[0].m_nQty == 10);
    CHECK(vecTrades[0].m_nRestingClient != vecTrades[0].m_nAggressorClient);
}

// ---------------------------------------------------------------- cancel / modify

void TestCancel()
{
    COrderBook            stBook("AAPL");
    std::vector<tagTrade> vecTrades;

    stBook.Add(MakeOrder(1, 1, ESide::BUY, EOrderType::LIMIT, Px(100), 10), vecTrades);
    CHECK(stBook.Cancel(1) == EStatus::OK);
    CHECK(stBook.ActiveOrders() == 0);

    CHECK(stBook.Cancel(1) == EStatus::UNKNOWN_ORDER);   // cancelling twice is ignored
    CHECK(stBook.Cancel(999) == EStatus::UNKNOWN_ORDER); // unknown order id

    tagBookTop stTop;
    stBook.GetTop(stTop);
    CHECK(stTop.m_nBidQty == 0);
}

void TestCancelCompletedOrder()
{
    COrderBook            stBook("AAPL");
    std::vector<tagTrade> vecTrades;

    stBook.Add(MakeOrder(1, 1, ESide::BUY, EOrderType::LIMIT, Px(100), 10), vecTrades);
    stBook.Add(MakeOrder(2, 2, ESide::SELL, EOrderType::LIMIT, Px(100), 10), vecTrades);
    CHECK(stBook.Cancel(1) == EStatus::UNKNOWN_ORDER);  // fully filled: gracefully ignored
}

void TestModifyQtyDownKeepsPriority()
{
    COrderBook            stBook("AAPL");
    std::vector<tagTrade> vecTrades;

    stBook.Add(MakeOrder(1, 1, ESide::BUY, EOrderType::LIMIT, Px(100), 10), vecTrades);
    stBook.Add(MakeOrder(2, 2, ESide::BUY, EOrderType::LIMIT, Px(100), 10), vecTrades);
    CHECK(stBook.Modify(1, Px(100), 5, vecTrades) == EStatus::OK);
    vecTrades.clear();

    stBook.Add(MakeOrder(3, 3, ESide::SELL, EOrderType::LIMIT, Px(100), 5), vecTrades);
    CHECK(vecTrades.size() == 1);
    CHECK(vecTrades[0].m_nRestingId == 1);  // still at the front of the queue
}

void TestModifyQtyUpResetsPriority()
{
    COrderBook            stBook("AAPL");
    std::vector<tagTrade> vecTrades;

    stBook.Add(MakeOrder(1, 1, ESide::BUY, EOrderType::LIMIT, Px(100), 10), vecTrades);
    stBook.Add(MakeOrder(2, 2, ESide::BUY, EOrderType::LIMIT, Px(100), 10), vecTrades);
    CHECK(stBook.Modify(1, Px(100), 20, vecTrades) == EStatus::OK);
    vecTrades.clear();

    stBook.Add(MakeOrder(3, 3, ESide::SELL, EOrderType::LIMIT, Px(100), 5), vecTrades);
    CHECK(vecTrades.size() == 1);
    CHECK(vecTrades[0].m_nRestingId == 2);  // order 1 went to the back
}

void TestModifyPriceResetsPriority()
{
    COrderBook            stBook("AAPL");
    std::vector<tagTrade> vecTrades;

    stBook.Add(MakeOrder(1, 1, ESide::BUY, EOrderType::LIMIT, Px(99), 10), vecTrades);
    stBook.Add(MakeOrder(2, 2, ESide::BUY, EOrderType::LIMIT, Px(100), 10), vecTrades);
    CHECK(stBook.Modify(1, Px(100), 10, vecTrades) == EStatus::OK);
    vecTrades.clear();

    stBook.Add(MakeOrder(3, 3, ESide::SELL, EOrderType::LIMIT, Px(100), 5), vecTrades);
    CHECK(vecTrades.size() == 1);
    CHECK(vecTrades[0].m_nRestingId == 2);  // order 1 joined the level behind order 2
}

void TestModifyCanTrade()
{
    COrderBook            stBook("AAPL");
    std::vector<tagTrade> vecTrades;

    stBook.Add(MakeOrder(1, 1, ESide::BUY, EOrderType::LIMIT, Px(99), 10), vecTrades);
    stBook.Add(MakeOrder(2, 2, ESide::SELL, EOrderType::LIMIT, Px(100), 10), vecTrades);
    vecTrades.clear();

    // Raising the bid across the ask matches immediately.
    CHECK(stBook.Modify(1, Px(100), 10, vecTrades) == EStatus::OK);
    CHECK(vecTrades.size() == 1);
    CHECK(vecTrades[0].m_nPrice == Px(100));
    CHECK(stBook.ActiveOrders() == 0);
}

void TestModifyErrors()
{
    COrderBook            stBook("AAPL");
    std::vector<tagTrade> vecTrades;

    stBook.Add(MakeOrder(1, 1, ESide::BUY, EOrderType::LIMIT, Px(100), 10), vecTrades);
    CHECK(stBook.Modify(42, Px(100), 5, vecTrades) == EStatus::UNKNOWN_ORDER);
    CHECK(stBook.Modify(1, Px(100), 0, vecTrades) == EStatus::INVALID_QUANTITY);
    CHECK(stBook.Modify(1, 0, 5, vecTrades) == EStatus::INVALID_PRICE);
}

void TestDuplicateInBook()
{
    COrderBook            stBook("AAPL");
    std::vector<tagTrade> vecTrades;

    CHECK(stBook.Add(MakeOrder(1, 1, ESide::BUY, EOrderType::LIMIT, Px(100), 10), vecTrades)
          == EStatus::OK);
    CHECK(stBook.Add(MakeOrder(1, 1, ESide::BUY, EOrderType::LIMIT, Px(100), 10), vecTrades)
          == EStatus::DUPLICATE_ORDER_ID);
}

void TestBookFull()
{
    COrderBook            stBook("AAPL", 2);
    std::vector<tagTrade> vecTrades;

    CHECK(stBook.Add(MakeOrder(1, 1, ESide::BUY, EOrderType::LIMIT, Px(100), 1), vecTrades)
          == EStatus::OK);
    CHECK(stBook.Add(MakeOrder(2, 1, ESide::BUY, EOrderType::LIMIT, Px(100), 1), vecTrades)
          == EStatus::OK);
    CHECK(stBook.Add(MakeOrder(3, 1, ESide::BUY, EOrderType::LIMIT, Px(100), 1), vecTrades)
          == EStatus::BOOK_FULL);
}

// ---------------------------------------------------------------- snapshot

void TestSnapshotRoundTrip()
{
    COrderBook            stBook("AAPL");
    std::vector<tagTrade> vecTrades;

    stBook.Add(MakeOrder(1, 1, ESide::BUY, EOrderType::LIMIT, Px(99.5), 10), vecTrades);
    stBook.Add(MakeOrder(2, 2, ESide::BUY, EOrderType::LIMIT, Px(99.5), 7), vecTrades);
    stBook.Add(MakeOrder(3, 3, ESide::BUY, EOrderType::LIMIT, Px(98), 5), vecTrades);
    stBook.Add(MakeOrder(4, 4, ESide::SELL, EOrderType::LIMIT, Px(101), 12), vecTrades);

    std::ostringstream ossSnap;
    stBook.SaveSnapshot(ossSnap);

    COrderBook         stRestored("AAPL");
    std::istringstream issSnap(ossSnap.str());
    CHECK(stRestored.LoadSnapshot(issSnap) == EStatus::OK);
    CHECK(stRestored.ActiveOrders() == stBook.ActiveOrders());
    CHECK(DepthText(stRestored) == DepthText(stBook));

    // Recovered book keeps time priority: order 1 still sits in front of order 2.
    vecTrades.clear();
    stRestored.Add(MakeOrder(9, 9, ESide::SELL, EOrderType::LIMIT, Px(99.5), 3), vecTrades);
    CHECK(vecTrades.size() == 1);
    CHECK(vecTrades[0].m_nRestingId == 1);
}

// ---------------------------------------------------------------- engine

void TestEngineValidation()
{
    CMatchingEngine stEngine;
    const std::uint32_t nIdx = stEngine.AddSymbol("AAPL");
    stEngine.Start();

    auto MakeCmd = [&](OrderId nId, EOrderType eType, Price nPrice, Qty nQty)
    {
        tagCommand stCmd;
        stCmd.m_eType      = ECmdType::NEW;
        stCmd.m_nSymbolIdx = nIdx;
        stCmd.m_stOrder    = MakeOrder(nId, 1, ESide::BUY, eType, nPrice, nQty);
        return stCmd;
    };

    tagCommand stGood = MakeCmd(1, EOrderType::LIMIT, Px(100), 10);
    CHECK(stEngine.SubmitAndWait(stGood) == EStatus::OK);

    tagCommand stDup = MakeCmd(1, EOrderType::LIMIT, Px(100), 10);
    CHECK(stEngine.SubmitAndWait(stDup) == EStatus::DUPLICATE_ORDER_ID);

    tagCommand stBadQty = MakeCmd(2, EOrderType::LIMIT, Px(100), 0);
    CHECK(stEngine.SubmitAndWait(stBadQty) == EStatus::INVALID_QUANTITY);

    tagCommand stBadPrice = MakeCmd(3, EOrderType::LIMIT, 0, 10);
    CHECK(stEngine.SubmitAndWait(stBadPrice) == EStatus::INVALID_PRICE);

    tagCommand stBadSymbol = MakeCmd(4, EOrderType::LIMIT, Px(100), 10);
    stBadSymbol.m_nSymbolIdx = 99;
    CHECK(stEngine.SubmitAndWait(stBadSymbol) == EStatus::UNKNOWN_SYMBOL);

    tagCommand stCancelUnknown;
    stCancelUnknown.m_eType            = ECmdType::CANCEL;
    stCancelUnknown.m_nSymbolIdx       = nIdx;
    stCancelUnknown.m_stOrder.m_nId    = 12345;
    CHECK(stEngine.SubmitAndWait(stCancelUnknown) == EStatus::UNKNOWN_ORDER);

    tagCommand stModifyUnknown;
    stModifyUnknown.m_eType         = ECmdType::MODIFY;
    stModifyUnknown.m_nSymbolIdx    = nIdx;
    stModifyUnknown.m_stOrder.m_nId = 12345;
    stModifyUnknown.m_nNewPrice     = Px(100);
    stModifyUnknown.m_nNewQty       = 5;
    CHECK(stEngine.SubmitAndWait(stModifyUnknown) == EStatus::UNKNOWN_ORDER);

    std::uint32_t nUnknown = 0;
    CHECK(!stEngine.FindSymbol("NOPE", nUnknown));
    stEngine.Stop();
}

// Every field the specification requires an order to carry is populated by the time the engine
// has accepted it.
void TestEngineStampsOrderFields()
{
    CMatchingEngine     stEngine;
    stEngine.AddSymbol("AAPL");
    const std::uint32_t nIdx = stEngine.AddSymbol("MSFT");
    stEngine.Start();

    tagCommand stCmd;
    stCmd.m_eType      = ECmdType::NEW;
    stCmd.m_nSymbolIdx = nIdx;
    stCmd.m_stOrder    = MakeOrder(1, 4242, ESide::SELL, EOrderType::LIMIT, Px(100), 25);
    stCmd.m_stOrder.m_nRemaining   = 0;  // the engine fills these in, not the caller
    stCmd.m_stOrder.m_nTimestampNs = 0;

    const std::uint64_t nBefore = NowNs();
    CHECK(stEngine.SubmitAndWait(stCmd) == EStatus::OK);
    const std::uint64_t nAfter = NowNs();

    CHECK(stCmd.m_stOrder.m_nId == 1);
    CHECK(stCmd.m_stOrder.m_nClientId == 4242);
    CHECK(stCmd.m_stOrder.m_nSymbolIdx == nIdx);
    CHECK(stCmd.m_stOrder.m_eSide == ESide::SELL);
    CHECK(stCmd.m_stOrder.m_eType == EOrderType::LIMIT);
    CHECK(stCmd.m_stOrder.m_nPrice == Px(100));
    CHECK(stCmd.m_stOrder.m_nQty == 25);
    CHECK(stCmd.m_stOrder.m_nRemaining == 25);
    CHECK(stCmd.m_stOrder.m_nTimestampNs >= nBefore && stCmd.m_stOrder.m_nTimestampNs <= nAfter);

    // A market order carries no price, whatever the caller passed.
    tagCommand stMarket;
    stMarket.m_eType      = ECmdType::NEW;
    stMarket.m_nSymbolIdx = nIdx;
    stMarket.m_stOrder    = MakeOrder(2, 1, ESide::BUY, EOrderType::MARKET, Px(999), 5);
    stMarket.m_stOrder.m_nPrice = Px(999);
    CHECK(stEngine.SubmitAndWait(stMarket) == EStatus::OK);
    CHECK(stMarket.m_stOrder.m_nPrice == 0);

    stEngine.Stop();
}

void TestEngineInvalidOrderType()
{
    CMatchingEngine     stEngine;
    const std::uint32_t nIdx = stEngine.AddSymbol("AAPL");
    stEngine.Start();

    tagCommand stCmd;
    stCmd.m_eType      = ECmdType::NEW;
    stCmd.m_nSymbolIdx = nIdx;
    stCmd.m_stOrder    = MakeOrder(1, 1, ESide::BUY, EOrderType::LIMIT, Px(100), 10);
    stCmd.m_stOrder.m_eType = static_cast<EOrderType>(99);  // not LIMIT, MARKET or IOC
    CHECK(stEngine.SubmitAndWait(stCmd) == EStatus::INVALID_ORDER_TYPE);

    // Rejected before it reached the book, so the id is still free.
    tagCommand stGood;
    stGood.m_eType      = ECmdType::NEW;
    stGood.m_nSymbolIdx = nIdx;
    stGood.m_stOrder    = MakeOrder(1, 1, ESide::BUY, EOrderType::LIMIT, Px(100), 10);
    CHECK(stEngine.SubmitAndWait(stGood) == EStatus::OK);

    stEngine.Stop();
}

// MARKET and IOC keep their "never rest" behaviour when driven through the engine.
void TestEngineMarketAndIoc()
{
    CMatchingEngine     stEngine;
    const std::uint32_t nIdx = stEngine.AddSymbol("AAPL");
    stEngine.Start();

    auto Send = [&](OrderId nId, ClientId nClient, ESide eSide, EOrderType eType, Price nPrice,
                    Qty nQty)
    {
        tagCommand stCmd;
        stCmd.m_eType      = ECmdType::NEW;
        stCmd.m_nSymbolIdx = nIdx;
        stCmd.m_stOrder    = MakeOrder(nId, nClient, eSide, eType, nPrice, nQty);
        return stEngine.SubmitAndWait(stCmd);
    };

    CHECK(Send(1, 1, ESide::SELL, EOrderType::LIMIT, Px(100), 10) == EStatus::OK);
    CHECK(Send(2, 2, ESide::BUY, EOrderType::MARKET, 0, 40) == EStatus::OK);
    CHECK(stEngine.TradeCount() == 1);

    std::vector<tagLevelView> vecBids;
    std::vector<tagLevelView> vecAsks;
    CHECK(stEngine.GetDepth("AAPL", 5, vecBids, vecAsks) == EStatus::OK);
    CHECK(vecBids.empty() && vecAsks.empty());  // market remainder never rested

    CHECK(Send(3, 1, ESide::SELL, EOrderType::LIMIT, Px(100), 10) == EStatus::OK);
    CHECK(Send(4, 2, ESide::BUY, EOrderType::IOC, Px(100), 40) == EStatus::OK);
    CHECK(stEngine.GetDepth("AAPL", 5, vecBids, vecAsks) == EStatus::OK);
    CHECK(vecBids.empty() && vecAsks.empty());  // IOC remainder never rested

    stEngine.Stop();
}

// A snapshot taken through the engine restores into a second engine.
void TestEngineSnapshotRecovery()
{
    const std::string strPath = "fastmatch_test_snapshot.txt";

    {
        CMatchingEngine     stEngine;
        const std::uint32_t nIdx = stEngine.AddSymbol("AAPL");
        stEngine.Start();
        for (OrderId nId = 1; nId <= 3; ++nId)
        {
            tagCommand stCmd;
            stCmd.m_eType      = ECmdType::NEW;
            stCmd.m_nSymbolIdx = nIdx;
            stCmd.m_stOrder    = MakeOrder(nId, static_cast<ClientId>(nId), ESide::BUY,
                                           EOrderType::LIMIT, Px(99), 10);
            CHECK(stEngine.SubmitAndWait(stCmd) == EStatus::OK);
        }
        stEngine.Stop();
        CHECK(stEngine.SaveSnapshot("AAPL", strPath) == EStatus::OK);
        CHECK(stEngine.SaveSnapshot("NOPE", strPath) == EStatus::UNKNOWN_SYMBOL);
    }

    CMatchingEngine stRecovered;
    stRecovered.AddSymbol("AAPL");
    CHECK(stRecovered.LoadSnapshot("AAPL", strPath) == EStatus::OK);
    CHECK(stRecovered.LoadSnapshot("NOPE", strPath) == EStatus::UNKNOWN_SYMBOL);

    std::vector<tagLevelView> vecBids;
    std::vector<tagLevelView> vecAsks;
    CHECK(stRecovered.GetDepth("AAPL", 5, vecBids, vecAsks) == EStatus::OK);
    CHECK(vecBids.size() == 1);
    CHECK(vecBids[0].m_nPrice == Px(99));
    CHECK(vecBids[0].m_nQty == 30);

    std::remove(strPath.c_str());
}

void TestEngineMultiSymbolIsolation()
{
    CMatchingEngine     stEngine;
    const std::uint32_t nA = stEngine.AddSymbol("AAPL");
    const std::uint32_t nB = stEngine.AddSymbol("MSFT");
    stEngine.Start();

    auto Send = [&](std::uint32_t nSym, OrderId nId, ClientId nClient, ESide eSide, Price nPrice,
                    Qty nQty)
    {
        tagCommand stCmd;
        stCmd.m_eType      = ECmdType::NEW;
        stCmd.m_nSymbolIdx = nSym;
        stCmd.m_stOrder    = MakeOrder(nId, nClient, eSide, EOrderType::LIMIT, nPrice, nQty);
        return stEngine.SubmitAndWait(stCmd);
    };

    CHECK(Send(nA, 1, 1, ESide::BUY, Px(100), 10) == EStatus::OK);
    CHECK(Send(nB, 2, 1, ESide::BUY, Px(100), 10) == EStatus::OK);
    // A sell on MSFT must not touch the AAPL book.
    CHECK(Send(nB, 3, 2, ESide::SELL, Px(100), 10) == EStatus::OK);
    CHECK(stEngine.TradeCount() == 1);

    std::vector<tagLevelView> vecBids;
    std::vector<tagLevelView> vecAsks;
    CHECK(stEngine.GetDepth("AAPL", 5, vecBids, vecAsks) == EStatus::OK);
    CHECK(vecAsks.empty());
    CHECK(vecBids.size() == 1);
    CHECK(vecBids[0].m_nPrice == Px(100));
    CHECK(vecBids[0].m_nQty == 10);
    stEngine.Stop();
}

void TestEngineMultiProducer()
{
    CMatchingEngine     stEngine;
    const std::uint32_t nIdx = stEngine.AddSymbol("AAPL");
    stEngine.Start();

    constexpr std::size_t kProducers = 4;
    constexpr std::size_t kPer       = 100;

    std::vector<std::thread> vecThreads;
    for (std::size_t t = 0; t < kProducers; ++t)
    {
        vecThreads.emplace_back(
            [&stEngine, nIdx, t]()
            {
                for (std::size_t i = 0; i < kPer; ++i)
                {
                    tagCommand stCmd;
                    stCmd.m_eType      = ECmdType::NEW;
                    stCmd.m_nSymbolIdx = nIdx;
                    stCmd.m_stOrder    = MakeOrder(static_cast<OrderId>(t * kPer + i + 1),
                                                   static_cast<ClientId>(t + 1), ESide::BUY,
                                                   EOrderType::LIMIT, Px(100), 1);
                    stEngine.SubmitAndWait(stCmd);
                }
            });
    }
    for (std::thread& stThread : vecThreads)
    {
        stThread.join();
    }

    // One big sell must consume exactly every resting buy, whichever order they arrived in.
    tagCommand stSell;
    stSell.m_eType      = ECmdType::NEW;
    stSell.m_nSymbolIdx = nIdx;
    stSell.m_stOrder =
        MakeOrder(999999, 99, ESide::SELL, EOrderType::LIMIT, Px(100), kProducers * kPer);
    CHECK(stEngine.SubmitAndWait(stSell) == EStatus::OK);
    CHECK(stEngine.TradeCount() == kProducers * kPer);

    std::vector<tagLevelView> vecBids;
    std::vector<tagLevelView> vecAsks;
    CHECK(stEngine.GetDepth("AAPL", 5, vecBids, vecAsks) == EStatus::OK);
    CHECK(vecBids.empty() && vecAsks.empty());  // book fully cleared
    stEngine.Stop();
}

}  // namespace

int main()
{
    TestTimePriority();
    TestPricePriority();
    TestAskSidePriority();
    TestPartialFillRests();
    TestNoCrossNoTrade();
    TestMarketOrder();
    TestIocOrder();
    TestSelfTradePrevention();
    TestCancel();
    TestCancelCompletedOrder();
    TestModifyQtyDownKeepsPriority();
    TestModifyQtyUpResetsPriority();
    TestModifyPriceResetsPriority();
    TestModifyCanTrade();
    TestModifyErrors();
    TestDuplicateInBook();
    TestBookFull();
    TestSnapshotRoundTrip();
    TestEngineValidation();
    TestEngineStampsOrderFields();
    TestEngineInvalidOrderType();
    TestEngineMarketAndIoc();
    TestEngineSnapshotRecovery();
    TestEngineMultiSymbolIsolation();
    TestEngineMultiProducer();

    std::cout << (g_nFailures == 0 ? "PASS " : "FAIL ") << (g_nChecks - g_nFailures) << "/"
              << g_nChecks << " checks\n";
    return g_nFailures == 0 ? 0 : 1;
}
