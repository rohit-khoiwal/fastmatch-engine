// fastmatch - CLI driver for the matching engine.
//
// Reads commands from a file argument (or stdin) and prints one line per event. Every command is
// submitted with SubmitAndWait, so the output is fully deterministic and usable as a fixture.
// Colour and the prompt appear only when the CLI is attached to a terminal, so piped output stays
// plain and byte-stable.

#include <unistd.h>

#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "../include/MatchingEngine.h"

namespace
{

// ---------------------------------------------------------------- presentation

constexpr const char* kAnsiReset = "\033[0m";
constexpr const char* kAnsiBold  = "\033[1m";
constexpr const char* kAnsiDim   = "\033[2m";
constexpr const char* kAnsiRed   = "\033[1;31m";
constexpr const char* kAnsiGreen = "\033[32m";
constexpr const char* kAnsiCyan  = "\033[1;36m";
constexpr const char* kAnsiBlue  = "\033[34m";

bool g_bColor  = false;  // stdout is a terminal
bool g_bPrompt = false;  // stdin is a terminal

// Filled by the matching thread while the CLI thread is parked in SubmitAndWait, drained by the
// CLI thread afterwards. Single command in flight at a time, so no lock is needed.
std::vector<std::string> g_vecEvents;

// Execution log, opened by --log. Written from the trade sink, same single-in-flight argument.
// Flushed per line: a log that only reaches disk on a clean exit is worthless after a Ctrl-C.
std::ofstream g_ofsLog;

// Quantity filled by the command currently in flight, summed by the trade sink.
Qty g_nFilledQty = 0;

std::string Trim(std::string strText)
{
    strText.erase(strText.find_last_not_of(' ') + 1);
    return strText;
}

std::string Paint(const char* pColor, const std::string& strText)
{
    const std::string strTrimmed = Trim(strText);
    return g_bColor ? std::string(pColor) + strTrimmed + kAnsiReset : strTrimmed;
}

// "TAG       rest of the line", tags padded to a common column.
std::string Ev(const char* pTag, const std::string& strRest)
{
    std::ostringstream oss;
    oss << std::left << std::setw(9) << pTag << strRest;
    return oss.str();
}

std::string Cell(const std::string& strText, int nWidth, bool bRight = false)
{
    std::ostringstream oss;
    oss << (bRight ? std::right : std::left) << std::setw(nWidth) << strText;
    return oss.str();
}

std::string IdCell(OrderId nOrderId)
{
    return Cell("#" + std::to_string(nOrderId), 7);
}

// "   99.5000 x   100", or a lone "--" for an empty side. Always 18 columns wide.
std::string PriceQty(Price nPrice, Qty nQty, bool bMarket = false)
{
    if (nQty == 0)
    {
        return Cell("--", 18, true);
    }
    const std::string strPrice = bMarket ? "MKT" : FormatPrice(nPrice);
    return Cell(strPrice, 10, true) + " x " + Cell(std::to_string(nQty), 5, true);
}

// Plain English for every rejection the engine can produce.
const char* RejectHint(EStatus eStatus)
{
    switch (eStatus)
    {
    case EStatus::DUPLICATE_ORDER_ID: return "order id already used - ids are unique across all symbols";
    case EStatus::INVALID_PRICE:      return "price must be greater than 0 for LIMIT and IOC orders";
    case EStatus::INVALID_QUANTITY:   return "quantity must be greater than 0";
    case EStatus::UNKNOWN_SYMBOL:     return "symbol was not created - see --symbols";
    case EStatus::INVALID_ORDER_TYPE: return "order type must be LIMIT, MARKET or IOC";
    case EStatus::UNKNOWN_ORDER:      return "no live order with that id on this symbol";
    case EStatus::BOOK_FULL:          return "order book is at capacity";
    case EStatus::QUEUE_FULL:         return "engine is not accepting commands";
    case EStatus::OK:                 return "";
    }
    return "";
}

void PrintOk(const char* pTag, const std::string& strRest)
{
    std::cout << Paint(kAnsiGreen, Ev(pTag, strRest)) << "\n";
}

void PrintReject(OrderId nOrderId, EStatus eStatus)
{
    std::cout << Paint(kAnsiRed, Ev("REJECT", IdCell(nOrderId) + Cell(StatusText(eStatus), 20)
                                                  + RejectHint(eStatus)))
              << "\n";
}

void PrintError(std::size_t nLineNo, const std::string& strWhat)
{
    std::cout << Paint(kAnsiRed, Ev("ERROR", Cell("line " + std::to_string(nLineNo), 9) + strWhat))
              << "\n";
}

void FlushEvents()
{
    for (const std::string& strLine : g_vecEvents)
    {
        std::cout << strLine << "\n";
    }
    g_vecEvents.clear();
}

// ---------------------------------------------------------------- usage

constexpr const char* kUsageNew =
    "NEW <orderid> <clientid> <symbol> <BUY|SELL> <LIMIT|MARKET|IOC> <price> <qty>";
constexpr const char* kUsageCancel   = "CANCEL <orderid> <symbol>";
constexpr const char* kUsageModify   = "MODIFY <orderid> <symbol> <newprice> <newqty>";
constexpr const char* kUsageBook     = "BOOK <symbol> [depth]";
constexpr const char* kUsageSnapshot = "SNAPSHOT <symbol> <file>";
constexpr const char* kUsageRestore  = "RESTORE <symbol> <file>";

void PrintUsage()
{
    std::cout <<
        "fastmatch - multi-symbol order matching engine\n"
        "\n"
        "usage:\n"
        "  fastmatch [input-file] [--symbols LIST] [--depth N]\n"
        "  fastmatch --help\n"
        "\n"
        "  Commands are read from input-file, or from stdin when no file is given\n"
        "  (works both interactively and with a pipe).\n"
        "\n"
        "options:\n"
        "  --symbols A,B,C   symbols to create\n"
        "                    (default ACC,RELIANCE,SBIN,ADANIPORTS)\n"
        "  --depth N         levels printed by BOOK (default 5)\n"
        "  --log FILE        append every execution to FILE\n"
        "\n"
        "commands ('#' starts a comment, blank lines are ignored):\n"
        "  NEW <orderid> <clientid> <symbol> <BUY|SELL> <LIMIT|MARKET|IOC> <price> <qty>\n"
        "  CANCEL <orderid> <symbol>\n"
        "  MODIFY <orderid> <symbol> <newprice> <newqty>\n"
        "  BOOK <symbol> [depth]\n"
        "  SNAPSHOT <symbol> <file>\n"
        "  RESTORE <symbol> <file>\n"
        "  HELP / QUIT\n"
        "\n"
        "  Prices are decimal with up to 4 places (99.50). MARKET orders ignore the\n"
        "  price field, pass 0. Order ids must be unique across every symbol.\n"
        "\n"
        "events printed back:\n"
        "  ACK <id>                  order accepted\n"
        "  REJECT <id> <REASON>      rejected, book unchanged\n"
        "  CANCELED <id>             order removed\n"
        "  MODIFIED <id>             order changed\n"
        "  TRADE <symbol> <price> x <qty> taker #<id> maker #<id>\n"
        "  MD <symbol> bid <price> x <qty>  ask <price> x <qty>\n"
        "  BOOK <symbol>             depth ladder, best prices in the middle\n"
        "  ERROR line <n>            line could not be understood\n"
        "\n"
        "examples:\n"
        "  fastmatch data/sample_input.txt\n"
        "  echo 'NEW 1 100 ACC BUY LIMIT 99.50 10' | fastmatch\n"
        "  fastmatch --symbols TCS,WIPRO --depth 3\n";
}

// ---------------------------------------------------------------- parsing

std::vector<std::string> Split(const std::string& strText, char cSep)
{
    std::vector<std::string> vecParts;
    std::string              strPart;
    std::istringstream       iss(strText);
    while (std::getline(iss, strPart, cSep))
    {
        if (!strPart.empty())
        {
            vecParts.push_back(strPart);
        }
    }
    return vecParts;
}

bool ParseSide(const std::string& strText, ESide& eOut)
{
    if (strText == "BUY")
    {
        eOut = ESide::BUY;
        return true;
    }
    if (strText == "SELL")
    {
        eOut = ESide::SELL;
        return true;
    }
    return false;
}

bool ParseType(const std::string& strText, EOrderType& eOut)
{
    if (strText == "LIMIT")
    {
        eOut = EOrderType::LIMIT;
        return true;
    }
    if (strText == "MARKET")
    {
        eOut = EOrderType::MARKET;
        return true;
    }
    if (strText == "IOC")
    {
        eOut = EOrderType::IOC;
        return true;
    }
    return false;
}

bool ParseU64(const std::string& strText, std::uint64_t& nOut)
{
    if (strText.empty())
    {
        return false;
    }
    std::uint64_t nValue = 0;
    for (char c : strText)
    {
        if (c < '0' || c > '9')
        {
            return false;
        }
        nValue = nValue * 10 + static_cast<std::uint64_t>(c - '0');
    }
    nOut = nValue;
    return true;
}

// ---------------------------------------------------------------- commands

void PrintBook(CMatchingEngine& stEngine, const std::string& strSymbol, std::size_t nDepth)
{
    std::vector<tagLevelView> vecBids;
    std::vector<tagLevelView> vecAsks;
    if (stEngine.GetDepth(strSymbol, nDepth, vecBids, vecAsks) != EStatus::OK)
    {
        PrintReject(0, EStatus::UNKNOWN_SYMBOL);
        return;
    }

    std::cout << Paint(kAnsiBold, Ev("BOOK", strSymbol)) << "\n";
    if (vecBids.empty() && vecAsks.empty())
    {
        std::cout << Paint(kAnsiDim, "         (empty)") << "\n";
        return;
    }

    // Asks worst price first, so the best ask and the best bid meet in the middle of the ladder.
    for (auto it = vecAsks.rbegin(); it != vecAsks.rend(); ++it)
    {
        std::cout << Paint(kAnsiRed, "    ASK  " + PriceQty(it->m_nPrice, it->m_nQty)) << "\n";
    }
    std::cout << Paint(kAnsiDim, "         ------------------") << "\n";
    for (const tagLevelView& stLevel : vecBids)
    {
        std::cout << Paint(kAnsiGreen, "    BID  " + PriceQty(stLevel.m_nPrice, stLevel.m_nQty))
                  << "\n";
    }
}

// One input line -> engine command -> printed result. Returns false on QUIT.
bool HandleLine(CMatchingEngine& stEngine, const std::string& strLine, std::size_t nLineNo,
                std::size_t nDefaultDepth)
{
    std::istringstream       iss(strLine);
    std::vector<std::string> vecTok;
    std::string              strTok;
    while (iss >> strTok)
    {
        vecTok.push_back(strTok);
    }
    if (vecTok.empty() || vecTok[0][0] == '#')
    {
        return true;
    }

    const std::string& strCmd = vecTok[0];
    g_vecEvents.clear();
    g_nFilledQty = 0;

    if (strCmd == "QUIT" || strCmd == "EXIT")
    {
        return false;
    }
    if (strCmd == "HELP")
    {
        PrintUsage();
        return true;
    }

    if (strCmd == "NEW")
    {
        if (vecTok.size() != 8)
        {
            PrintError(nLineNo, std::string("NEW takes 7 arguments:  ") + kUsageNew);
            return true;
        }

        tagCommand    stCmd;
        std::uint64_t nClientId  = 0;
        std::uint32_t nSymbolIdx = 0;

        if (!ParseU64(vecTok[1], stCmd.m_stOrder.m_nId))
        {
            PrintError(nLineNo, "order id must be a positive integer, got \"" + vecTok[1] + "\"");
            return true;
        }
        if (!ParseU64(vecTok[2], nClientId))
        {
            PrintError(nLineNo, "client id must be a positive integer, got \"" + vecTok[2] + "\"");
            return true;
        }
        if (!ParseU64(vecTok[7], stCmd.m_stOrder.m_nQty))
        {
            PrintError(nLineNo, "quantity must be a positive integer, got \"" + vecTok[7] + "\"");
            return true;
        }
        if (!ParseSide(vecTok[4], stCmd.m_stOrder.m_eSide))
        {
            PrintError(nLineNo, "side must be BUY or SELL, got \"" + vecTok[4] + "\"");
            return true;
        }
        if (!ParseType(vecTok[5], stCmd.m_stOrder.m_eType))
        {
            PrintReject(stCmd.m_stOrder.m_nId, EStatus::INVALID_ORDER_TYPE);
            return true;
        }
        if (!ParsePrice(vecTok[6], stCmd.m_stOrder.m_nPrice))
        {
            PrintError(nLineNo, "price must be a decimal number, got \"" + vecTok[6] + "\"");
            return true;
        }
        if (!stEngine.FindSymbol(vecTok[3], nSymbolIdx))
        {
            PrintReject(stCmd.m_stOrder.m_nId, EStatus::UNKNOWN_SYMBOL);
            return true;
        }

        stCmd.m_eType               = ECmdType::NEW;
        stCmd.m_nSymbolIdx          = nSymbolIdx;
        stCmd.m_stOrder.m_nClientId = static_cast<ClientId>(nClientId);

        const bool    bMarket = stCmd.m_stOrder.m_eType == EOrderType::MARKET;
        const bool    bRests  = stCmd.m_stOrder.m_eType == EOrderType::LIMIT;
        const EStatus eStatus = stEngine.SubmitAndWait(stCmd);
        if (eStatus != EStatus::OK)
        {
            PrintReject(stCmd.m_stOrder.m_nId, eStatus);
            FlushEvents();
            return true;
        }

        PrintOk("ACK", IdCell(stCmd.m_stOrder.m_nId) + Cell(vecTok[3], 11) + Cell(vecTok[4], 5)
                           + Cell(vecTok[5], 7)
                           + PriceQty(stCmd.m_stOrder.m_nPrice, stCmd.m_stOrder.m_nQty, bMarket));
        FlushEvents();

        // MARKET and IOC never rest, so an unfilled remainder simply disappears. Say so, or the
        // order looks like it vanished between the ACK and the book.
        if (!bRests && g_nFilledQty < stCmd.m_stOrder.m_nQty)
        {
            const Qty nUnfilled = stCmd.m_stOrder.m_nQty - g_nFilledQty;
            std::cout << Paint(kAnsiDim,
                               Ev("EXPIRED", IdCell(stCmd.m_stOrder.m_nId) + Cell(vecTok[3], 11)
                                                 + Cell(vecTok[5], 7) + "unfilled "
                                                 + std::to_string(nUnfilled)
                                                 + " cancelled - never rests on the book"))
                      << "\n";
        }
        return true;
    }

    if (strCmd == "CANCEL")
    {
        if (vecTok.size() != 3)
        {
            PrintError(nLineNo, std::string("CANCEL takes 2 arguments:  ") + kUsageCancel);
            return true;
        }

        tagCommand    stCmd;
        std::uint32_t nSymbolIdx = 0;
        if (!ParseU64(vecTok[1], stCmd.m_stOrder.m_nId))
        {
            PrintError(nLineNo, "order id must be a positive integer, got \"" + vecTok[1] + "\"");
            return true;
        }
        if (!stEngine.FindSymbol(vecTok[2], nSymbolIdx))
        {
            PrintReject(stCmd.m_stOrder.m_nId, EStatus::UNKNOWN_SYMBOL);
            return true;
        }

        stCmd.m_eType      = ECmdType::CANCEL;
        stCmd.m_nSymbolIdx = nSymbolIdx;

        const EStatus eStatus = stEngine.SubmitAndWait(stCmd);
        if (eStatus == EStatus::OK)
        {
            PrintOk("CANCELED", IdCell(stCmd.m_stOrder.m_nId) + Cell(vecTok[2], 11));
        }
        else
        {
            PrintReject(stCmd.m_stOrder.m_nId, eStatus);
        }
        FlushEvents();
        return true;
    }

    if (strCmd == "MODIFY")
    {
        if (vecTok.size() != 5)
        {
            PrintError(nLineNo, std::string("MODIFY takes 4 arguments:  ") + kUsageModify);
            return true;
        }

        tagCommand    stCmd;
        std::uint32_t nSymbolIdx = 0;
        if (!ParseU64(vecTok[1], stCmd.m_stOrder.m_nId))
        {
            PrintError(nLineNo, "order id must be a positive integer, got \"" + vecTok[1] + "\"");
            return true;
        }
        if (!ParseU64(vecTok[4], stCmd.m_nNewQty))
        {
            PrintError(nLineNo, "quantity must be a positive integer, got \"" + vecTok[4] + "\"");
            return true;
        }
        if (!ParsePrice(vecTok[3], stCmd.m_nNewPrice))
        {
            PrintError(nLineNo, "price must be a decimal number, got \"" + vecTok[3] + "\"");
            return true;
        }
        if (!stEngine.FindSymbol(vecTok[2], nSymbolIdx))
        {
            PrintReject(stCmd.m_stOrder.m_nId, EStatus::UNKNOWN_SYMBOL);
            return true;
        }

        stCmd.m_eType      = ECmdType::MODIFY;
        stCmd.m_nSymbolIdx = nSymbolIdx;

        const EStatus eStatus = stEngine.SubmitAndWait(stCmd);
        if (eStatus == EStatus::OK)
        {
            PrintOk("MODIFIED", IdCell(stCmd.m_stOrder.m_nId) + Cell(vecTok[2], 11)
                                    + PriceQty(stCmd.m_nNewPrice, stCmd.m_nNewQty));
        }
        else
        {
            PrintReject(stCmd.m_stOrder.m_nId, eStatus);
        }
        FlushEvents();
        return true;
    }

    // BOOK / SNAPSHOT / RESTORE read or replace the book directly. Safe here because every
    // command is awaited, so no symbol has work in flight when these run.
    if (strCmd == "BOOK")
    {
        if (vecTok.size() < 2 || vecTok.size() > 3)
        {
            PrintError(nLineNo, std::string("BOOK takes 1 or 2 arguments:  ") + kUsageBook);
            return true;
        }
        std::uint64_t nDepth = nDefaultDepth;
        if (vecTok.size() == 3 && !ParseU64(vecTok[2], nDepth))
        {
            PrintError(nLineNo, "depth must be a positive integer, got \"" + vecTok[2] + "\"");
            return true;
        }
        PrintBook(stEngine, vecTok[1], nDepth);
        return true;
    }

    if (strCmd == "SNAPSHOT")
    {
        if (vecTok.size() != 3)
        {
            PrintError(nLineNo, std::string("SNAPSHOT takes 2 arguments:  ") + kUsageSnapshot);
            return true;
        }
        const EStatus eStatus = stEngine.SaveSnapshot(vecTok[1], vecTok[2]);
        if (eStatus == EStatus::OK)
        {
            PrintOk("SNAPSHOT", Cell(vecTok[1], 11) + "-> " + vecTok[2]);
        }
        else
        {
            PrintReject(0, eStatus);
        }
        return true;
    }

    if (strCmd == "RESTORE")
    {
        if (vecTok.size() != 3)
        {
            PrintError(nLineNo, std::string("RESTORE takes 2 arguments:  ") + kUsageRestore);
            return true;
        }
        const EStatus eStatus = stEngine.LoadSnapshot(vecTok[1], vecTok[2]);
        if (eStatus == EStatus::OK)
        {
            PrintOk("RESTORE", Cell(vecTok[1], 11) + "<- " + vecTok[2]);
        }
        else
        {
            PrintReject(0, eStatus);
        }
        return true;
    }

    PrintError(nLineNo, "unknown command \"" + strCmd + "\" - type HELP for the command list");
    return true;
}

}  // namespace

int main(int argc, char** argv)
{
    std::string              strInputPath;
    std::string              strLogPath;
    std::vector<std::string> vecSymbols{"ACC", "RELIANCE", "SBIN", "ADANIPORTS"};
    std::size_t              nDepth = 5;

    for (int i = 1; i < argc; ++i)
    {
        const std::string strArg = argv[i];
        if (strArg == "--help" || strArg == "-h")
        {
            PrintUsage();
            return 0;
        }
        if (strArg == "--symbols" && i + 1 < argc)
        {
            vecSymbols = Split(argv[++i], ',');
        }
        else if (strArg == "--depth" && i + 1 < argc)
        {
            nDepth = static_cast<std::size_t>(std::stoul(argv[++i]));
        }
        else if (strArg == "--log" && i + 1 < argc)
        {
            strLogPath = argv[++i];
        }
        else
        {
            strInputPath = strArg;
        }
    }

    g_bColor  = isatty(STDOUT_FILENO) != 0;
    g_bPrompt = strInputPath.empty() && isatty(STDIN_FILENO) != 0;

    if (!strLogPath.empty())
    {
        g_ofsLog.open(strLogPath, std::ios::app);
        if (!g_ofsLog)
        {
            std::cerr << Paint(kAnsiRed, "cannot open log file " + strLogPath) << "\n";
            return 1;
        }
        g_ofsLog << "# ts_ns symbol price qty taker_order taker_client maker_order maker_client"
                 << std::endl;
    }

    CMatchingEngine stEngine;
    for (const std::string& strSymbol : vecSymbols)
    {
        stEngine.AddSymbol(strSymbol);
    }

    stEngine.SetTradeSink(
        [](const tagTrade& stTrade, const std::string& strSymbol)
        {
            g_nFilledQty += stTrade.m_nQty;
            g_vecEvents.push_back(Paint(
                kAnsiCyan, Ev("TRADE", Cell(strSymbol, 11) + PriceQty(stTrade.m_nPrice, stTrade.m_nQty)
                                           + "   taker #" + std::to_string(stTrade.m_nAggressorId)
                                           + "  maker #" + std::to_string(stTrade.m_nRestingId))));

            if (g_ofsLog.is_open())
            {
                g_ofsLog << stTrade.m_nTimestampNs << " " << strSymbol << " "
                         << FormatPrice(stTrade.m_nPrice) << " " << stTrade.m_nQty << " "
                         << stTrade.m_nAggressorId << " " << stTrade.m_nAggressorClient << " "
                         << stTrade.m_nRestingId << " " << stTrade.m_nRestingClient
                         << std::endl;
            }
        });

    stEngine.SetMarketDataSink(
        [](const tagBookTop& stTop, const std::string& strSymbol)
        {
            g_vecEvents.push_back(Paint(
                kAnsiBlue, Ev("MD", Cell(strSymbol, 11) + "bid " + PriceQty(stTop.m_nBidPrice, stTop.m_nBidQty)
                                        + "   ask " + PriceQty(stTop.m_nAskPrice, stTop.m_nAskQty))));
        });

    stEngine.Start();

    std::ifstream ifs;
    if (!strInputPath.empty())
    {
        ifs.open(strInputPath);
        if (!ifs)
        {
            std::cerr << Paint(kAnsiRed, "cannot open " + strInputPath) << "\n";
            return 1;
        }
    }
    std::istream& is = strInputPath.empty() ? std::cin : ifs;

    if (g_bPrompt)
    {
        std::string strList;
        for (const std::string& strSymbol : vecSymbols)
        {
            strList += (strList.empty() ? "" : " ") + strSymbol;
        }
        std::cout << Paint(kAnsiBold, "fastmatch") << "  symbols: " << strList
                  << "  depth: " << nDepth << "\n"
                  << Paint(kAnsiDim, "type HELP for commands, QUIT to exit") << "\n\n";
    }

    std::string strLine;
    std::size_t nLineNo = 0;
    while (true)
    {
        if (g_bPrompt)
        {
            std::cout << Paint(kAnsiDim, "fastmatch>") << " " << std::flush;
        }
        if (!std::getline(is, strLine))
        {
            break;
        }
        ++nLineNo;
        if (!HandleLine(stEngine, strLine, nLineNo, nDepth))
        {
            break;
        }
    }

    stEngine.Stop();
    return 0;
}
