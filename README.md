# fastmatch_engine

A multi-symbol electronic order matching engine in C++20. Price-time priority, limit / market /
IOC / cancel / modify, self-trade prevention, snapshots and recovery, a CLI driver and a load
generator. No external dependencies.

```
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure

./build/fastmatch data/sample_input.txt
./build/fastmatch_bench --threads 2 --symbols 4 --orders 1000000
```

### Checking the whole submission in one command

```
./verify.sh          # build, unit tests, sample session, execution log, errors, benchmark
./verify.sh --tsan   # the same, plus a ThreadSanitizer run of the test suite
```

It builds from scratch with the provided `CMakeLists.txt` and fails loudly on a compiler warning,
a failing assertion, output that does not match `data/sample_output.txt`, output that is not
identical across two runs, a missing execution log, an unreported rejection, or a benchmark that
omits any required metric. Exit status is the number of failed checks.

---

## Architecture

```
  producer threads                per-symbol lanes                     sinks
  ----------------                ----------------                     -----
   thread 0 ─┐        ┌──────────────────────────────────────┐
   thread 1 ─┼─Submit─┤ ring queue ACC → matcher → book ACC├─┬─→ trade sink   (execution log)
   thread 2 ─┤        ├──────────────────────────────────────┤ ├─→ market data  (top of book)
   thread N ─┘        │ ring queue RELIANCE → matcher → book RELIANCE│ └─→ reject sink   (errors)
                      └──────────────────────────────────────┘
```

* `CMatchingEngine` owns one **lane** per symbol: an order book, a bounded lock-free MPSC queue,
  and exactly one matching thread.
* Producers validate cheaply, claim the order id, and push the command into the symbol's queue.
  They never touch a book.
* The matching thread pops commands in queue order and is the only writer of its book, so the
  book itself needs no locks or atomics.
* After every book change the engine publishes top of book to the market-data sink; every fill
  goes to the trade sink; every rejection goes to the reject sink.

### Source layout

| Path | Contents |
|---|---|
| `include/Types.h` | enums, `tagOrder`, `tagCommand`, `tagTrade`, price fixed-point helpers |
| `include/RingQueue.h` | bounded lock-free MPSC ring buffer |
| `include/OrderBook.h`, `src/OrderBook.cpp` | single-symbol book: matching, cancel, modify, snapshot |
| `include/MatchingEngine.h`, `src/MatchingEngine.cpp` | symbol registry, threading, validation, sinks |
| `src/main.cpp` | `fastmatch` CLI |
| `src/benchmark.cpp` | `fastmatch_bench` load generator |
| `tests/test_engine.cpp` | unit tests (121 assertions, 25 cases) |
| `data/` | sample input, sample output, sample execution log, sample benchmark output |

---

## Data structures

| Structure | Type | Why |
|---|---|---|
| Bid levels | `std::map<Price, tagLevel, std::greater<>>` | ordered; `begin()` is the best bid in O(1) |
| Ask levels | `std::map<Price, tagLevel, std::less<>>` | `begin()` is the best ask |
| Orders at a level | intrusive doubly-linked FIFO of pool indices | O(1) append, O(1) unlink from the middle (needed by cancel and by self-trade skipping) |
| Order storage | `std::vector<tagOrder>` pool + `std::vector<Index>` free list | preallocated: **no heap allocation per order**, dense and cache-friendly |
| Order lookup | `std::unordered_map<OrderId, Index>` | O(1) cancel / modify by id |
| Command transport | Vyukov bounded MPSC ring, power-of-two, cache-line padded cursors | lock-free push, no allocation, no false sharing |
| Global id registry | 64 sharded `unordered_set<OrderId>` + mutex | order ids are unique across all symbols, so this check cannot live inside one book |

Prices are `std::int64_t` ticks (`price × 10000`). No floating point is used anywhere on the
matching path — comparisons are exact.

`tagOrder` is a trivially copyable POD of 64 bytes (one cache line), so commands travel through
the queue by value with no indirection and no ownership questions.

### Complexity

`P` = distinct price levels on a side, `N` = resting orders, `F` = orders touched by one match.

| Operation | Time | Notes |
|---|---|---|
| Add, no match | `O(log P)` | one map lookup / insert |
| Add, matching | `O(log P + F)` | plus `O(log P)` per level fully consumed and erased |
| Cancel | `O(1)` avg | hash lookup + intrusive unlink; `O(log P)` only when the level empties |
| Modify (quantity down) | `O(1)` avg | in-place, keeps its place in the FIFO |
| Modify (price / quantity up) | `O(log P + F)` | cancel + re-add, may trade immediately |
| Best bid / ask | `O(1)` | `map::begin()` |
| Depth of `k` levels | `O(k)` | |
| Snapshot save | `O(N log N)` | sorted by timestamp so recovery restores the exact FIFO order |
| Snapshot load | `O(N log P)` | |

Space: `O(C + P + N)` per symbol, where `C` is the configured pool capacity —
`capacity × 64 bytes` allocated once at construction (default 65 536 orders = 4 MB), plus the
command queue (`65 536 × 128 bytes` = 8 MB) and the two maps. Both capacities are constructor
arguments; the benchmark sizes the pool from its order count.

---

## Matching rules

* **Price-time priority.** Buys: higher price first; sells: lower price first; ties broken by
  arrival order at that level.
* **Trade price is always the resting order's price.**
* Partial, multiple and complete fills are all supported; a `LIMIT` remainder rests on the book.
* `MARKET` ignores price, consumes liquidity until exhausted, and drops any remainder.
* `IOC` matches at its limit price and drops any remainder.
* `MODIFY`: price change or quantity **increase** loses time priority (cancel + re-add with a new
  timestamp, and it may trade immediately); quantity **decrease** keeps the original position.
  Reducing quantity to at or below the already-filled amount cancels the order.
* `CANCEL` of an unknown or already-completed order returns `UNKNOWN_ORDER` and changes nothing.

### Self-trade prevention

Policy: **skip and continue**. When the aggressor meets its own client's resting order, that order
is skipped and matching continues deeper into the book — nothing is cancelled on either side.

Consequence, visible in the sample output: an aggressive remainder can rest at a price that
crosses the client's own order, so a book may show `bid 10.00` and `ask 10.00` for the same client
pair. The two orders can never trade with each other, so the book stays consistent. Cancel-newest
or cancel-oldest policies avoid the crossed display at the cost of cancelling resting liquidity;
skip-and-continue was chosen because it never removes an order the client did not ask to remove.

### Error handling

Every request returns an `EStatus`; nothing throws on the matching path.

`DUPLICATE_ORDER_ID`, `INVALID_PRICE`, `INVALID_QUANTITY`, `UNKNOWN_SYMBOL`, `INVALID_ORDER_TYPE`,
`UNKNOWN_ORDER`, `BOOK_FULL`, `QUEUE_FULL`.

Symbol, price, quantity and order-type checks run on the producer thread before anything is
queued, so bad input never reaches a matching thread. Duplicate ids are caught by the global
registry; order-state errors (unknown order, book full) can only be known by the book and are
reported by the matching thread.

---

## Threading model

* **Multiple producers, one matching thread per symbol.** Producers call `Submit` from any thread;
  each symbol has a single consumer.
* **Determinism.** A symbol's commands are processed strictly in the order they were accepted into
  its queue, by a single thread, against a book no other thread can touch. The same queue order
  always produces the same trades. Across symbols there is no ordering relationship — and none is
  needed, since books are independent.
* Note that time priority is the **queue arrival order**, not the wall-clock timestamp stamped at
  submission. Under contention two producers can stamp in one order and enqueue in the other; the
  book's FIFO is the authority, and the timestamp is informational.
* `SubmitAndWait` blocks the caller until the matching thread has processed the command. The CLI
  uses it, which is why its output is reproducible byte-for-byte.
* Matching threads spin and `yield` on an empty queue rather than blocking on a condition
  variable — lowest wake-up latency, at the cost of a busy core per symbol. **Keep
  `producers + symbols` at or below the core count**; oversubscription is what dominates the
  latency tail (see below).
* `SaveSnapshot` / `LoadSnapshot` / `PrintDepth` read or replace the book directly and are meant
  for a quiesced engine. The CLI awaits every command, so no work is ever in flight when it calls
  them.

---

## Snapshots and recovery

Line-based text, so a snapshot can be read, diffed and edited by hand:

```
SYMBOL ACC
ORDER <id> <client> <B|S> <price> <qty> <remaining> <timestamp_ns>
END
```

Orders are written in ascending timestamp order, so replaying them rebuilds every price level's
FIFO exactly. `TestSnapshotRoundTrip` asserts that a restored book has identical depth *and*
identical time priority.

---

## CLI walkthrough

`fastmatch` drives the engine from a script or from your keyboard. Every command is submitted and
**awaited**, so what you see is the complete, ordered consequence of that one command before the
next is read.

Output is column-aligned and colour-coded (green accepted, cyan trades, blue market data, red
rejections) **when stdout is a terminal**. Redirect it to a file or a pipe and you get the same
layout without escape codes, so scripted output stays plain and byte-stable.

### 1. Start it

```
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j

./build/fastmatch                          # interactive, symbols ACC,RELIANCE,SBIN
./build/fastmatch data/sample_input.txt    # replay a script
echo 'NEW 1 100 ACC BUY LIMIT 99.50 10' | ./build/fastmatch      # pipe one command
./build/fastmatch --symbols TCS,WIPRO --depth 3                     # your own symbols
./build/fastmatch data/sample_input.txt --log exec.log            # also write an execution log
./build/fastmatch --help                                          # full reference
```

Interactively you get a banner and a prompt:

```
fastmatch  symbols: ACC RELIANCE SBIN ADANIPORTS  depth: 5
type HELP for commands, QUIT to exit

fastmatch> 
```

Symbols must exist before you trade them: they come from `--symbols`, and anything else is
rejected with `UNKNOWN_SYMBOL`. `QUIT` or Ctrl-D shuts the engine down cleanly.

### 2. The commands

| Command | Fields |
|---|---|
| `NEW` | `<orderid> <clientid> <symbol> <BUY\|SELL> <LIMIT\|MARKET\|IOC> <price> <qty>` |
| `CANCEL` | `<orderid> <symbol>` |
| `MODIFY` | `<orderid> <symbol> <newprice> <newqty>` |
| `BOOK` | `<symbol> [depth]` |
| `SNAPSHOT` | `<symbol> <file>` |
| `RESTORE` | `<symbol> <file>` |
| `HELP` / `QUIT` | — |

`--log FILE` appends one line per execution — `ts_ns symbol price qty taker_order taker_client
maker_order maker_client` — for an execution log independent of the terminal output.
`data/sample_execution.log` is the sample session's. Each line is flushed as it is written, so the
log is complete even if the process is killed rather than shut down with `QUIT`.

* **orderid** — yours to choose, and unique across *all* symbols, forever. Reusing one gets
  `DUPLICATE_ORDER_ID`.
* **clientid** — who is trading. Two orders with the same client id will never trade with each
  other (see self-trade prevention).
* **price** — decimal, up to 4 places (`99.50`, `0.0125`). Stored as integer ticks, so comparisons
  are exact. `MARKET` ignores this field — pass `0`, and the acknowledgement shows `MKT`.
* **qty** — positive integer.
* `#` starts a comment; blank lines are ignored.

### 3. Reading the output

| Line | Meaning |
|---|---|
| `ACK      #4     ACC        SELL LIMIT     99.5000 x   160` | accepted — it may still have traded, see the `TRADE` lines below it |
| `TRADE    ACC           99.5000 x   100   taker #4  maker #1` | a fill, **priced at the resting (maker) order** |
| `MD       ACC        bid    99.0000 x   200   ask    99.5000 x    60` | top of book after the change; `--` means that side is empty |
| `CANCELED #11    RELIANCE` / `MODIFIED #10    RELIANCE      50.0000 x    40` | order removed / changed |
| `EXPIRED  #6     ACC        IOC    unfilled 50 cancelled…` | a MARKET or IOC remainder that found no liquidity — these types never rest |
| `REJECT   #21    INVALID_PRICE       price must be greater than 0…` | refused — status code **and** the reason in plain English |
| `ERROR    line 17  unknown command "HELLO" …` | the line itself was malformed, with what was expected |
| `BOOK     ACC` + ladder | depth, printed only in response to `BOOK` |

`MD` is printed after **every** book change, so a `NEW` that trades prints `ACK`, then one `TRADE`
per fill, then one `MD`.

`BOOK` prints a ladder with asks above bids and the **best prices meeting at the separator**, the
way a depth window is normally read — top of the book is the middle, not the top of the screen:

```
BOOK     ACC
    ASK    100.5000 x   150
    ASK     99.5000 x    60     <- best ask
         ------------------
    BID     99.0000 x   200     <- best bid
```

Symbol names are padded to a fixed column, so a long ticker like `ADANIPORTS` lines up with a
short one like `ACC`.

### 4. A session, step by step

Started with `./build/fastmatch --symbols ACC,RELIANCE`. Lines you type are marked `>>>`.

**Build a book.** An empty book says so, then three orders rest:

```
>>> BOOK ACC
  BOOK     ACC
           (empty)

>>> NEW 1 7001 ACC BUY LIMIT 99.50 100
  ACK      #1     ACC        BUY  LIMIT     99.5000 x   100
  MD       ACC        bid    99.5000 x   100   ask                 --

>>> NEW 2 7001 ACC BUY LIMIT 99.00 200
  ACK      #2     ACC        BUY  LIMIT     99.0000 x   200
  MD       ACC        bid    99.5000 x   100   ask                 --    <- 99.00 sits behind 99.50

>>> NEW 3 7002 ACC SELL LIMIT 100.50 150
  ACK      #3     ACC        SELL LIMIT    100.5000 x   150
  MD       ACC        bid    99.5000 x   100   ask   100.5000 x   150

>>> BOOK ACC
  BOOK     ACC
      ASK    100.5000 x   150
           ------------------
      BID     99.5000 x   100
      BID     99.0000 x   200
```

**Cross the spread.** A sell limit at 99.50 takes the 99.50 bid; it cannot reach the 99.00 bid, so
its remaining 60 rests as the new best ask:

```
>>> NEW 4 7003 ACC SELL LIMIT 99.50 160
  ACK      #4     ACC        SELL LIMIT     99.5000 x   160
  TRADE    ACC           99.5000 x   100   taker #4  maker #1
  MD       ACC        bid    99.0000 x   200   ask    99.5000 x    60
```

**Market order.** Ignores price, sweeps levels in order, drops anything it cannot fill. Here 200
buys eat all 60 at 99.50, then 140 of the 150 at 100.50 — note the two different trade prices:

```
>>> NEW 5 7004 ACC BUY MARKET 0 200
  ACK      #5     ACC        BUY  MARKET        MKT x   200
  TRADE    ACC           99.5000 x    60   taker #5  maker #4
  TRADE    ACC          100.5000 x   140   taker #5  maker #3
  MD       ACC        bid    99.0000 x   200   ask   100.5000 x    10
```

**IOC.** Fills what it can right now, cancels the rest — 250 offered, 200 filled, 50 dropped:

```
>>> NEW 6 7005 ACC SELL IOC 99.00 250
  ACK      #6     ACC        SELL IOC       99.0000 x   250
  TRADE    ACC           99.0000 x   200   taker #6  maker #2
  MD       ACC        bid                 --   ask   100.5000 x    10
  EXPIRED  #6     ACC        IOC    unfilled 50 cancelled - never rests on the book
```

**Where did my MARKET or IOC order go?** Neither type ever rests, so anything they cannot fill
immediately is cancelled and will never appear in `BOOK`. That is the specified behaviour, not a
lost order, and the `EXPIRED` line names the quantity that was dropped — including the case where
a market order hits an empty book and fills nothing at all:

```
>>> NEW 1 1 ACC BUY MARKET 0 100
  ACK      #1     ACC        BUY  MARKET        MKT x   100
  MD       ACC        bid                 --   ask                 --
  EXPIRED  #1     ACC        MARKET unfilled 100 cancelled - never rests on the book
```

**Modify.** Reducing quantity keeps your place in the queue; changing price sends you to the back
of the new level (and can trade immediately). Order 10 arrived before order 11:

```
>>> NEW 10 8001 RELIANCE BUY LIMIT 50.00 100
  ACK      #10    RELIANCE   BUY  LIMIT     50.0000 x   100
>>> NEW 11 8002 RELIANCE BUY LIMIT 50.00 100
  ACK      #11    RELIANCE   BUY  LIMIT     50.0000 x   100
  MD       RELIANCE   bid    50.0000 x   200   ask                 --

>>> MODIFY 10 RELIANCE 50.00 40                <- quantity down: priority kept
  MODIFIED #10    RELIANCE      50.0000 x    40
  MD       RELIANCE   bid    50.0000 x   140   ask                 --

>>> NEW 12 8003 RELIANCE SELL LIMIT 50.00 40
  ACK      #12    RELIANCE   SELL LIMIT     50.0000 x    40
  TRADE    RELIANCE      50.0000 x    40   taker #12  maker #10   <- order 10 still first in line

>>> MODIFY 11 RELIANCE 51.00 100               <- price change: new timestamp, back of the queue
  MODIFIED #11    RELIANCE      51.0000 x   100
  MD       RELIANCE   bid    51.0000 x   100   ask                 --
```

**Cancel,** including the harmless second attempt:

```
>>> CANCEL 11 RELIANCE
  CANCELED #11    RELIANCE
  MD       RELIANCE   bid                 --   ask                 --

>>> CANCEL 11 RELIANCE
  REJECT   #11    UNKNOWN_ORDER       no live order with that id on this symbol
```

### 5. Every rejection you can provoke

Each one names the status **and** explains it; the book is untouched and the session continues.

```
>>> NEW 10 8001 RELIANCE BUY LIMIT 50.00 10
  REJECT   #10    DUPLICATE_ORDER_ID  order id already used - ids are unique across all symbols

>>> NEW 20 8001 INFY BUY LIMIT 50.00 10
  REJECT   #20    UNKNOWN_SYMBOL      symbol was not created - see --symbols

>>> NEW 21 8001 RELIANCE BUY LIMIT 0 10
  REJECT   #21    INVALID_PRICE       price must be greater than 0 for LIMIT and IOC orders

>>> NEW 22 8001 RELIANCE BUY LIMIT 50.00 0
  REJECT   #22    INVALID_QUANTITY    quantity must be greater than 0

>>> NEW 23 8001 RELIANCE BUY STOP 50.00 10
  REJECT   #23    INVALID_ORDER_TYPE  order type must be LIMIT, MARKET or IOC

>>> CANCEL 999 RELIANCE
  REJECT   #999   UNKNOWN_ORDER       no live order with that id on this symbol

>>> MODIFY 999 RELIANCE 50.00 10
  REJECT   #999   UNKNOWN_ORDER       no live order with that id on this symbol
```

Malformed lines are reported separately from rejected orders, and say what was expected:

```
>>> HELLO WORLD
  ERROR    line 17  unknown command "HELLO" - type HELP for the command list

>>> NEW 1 2 ACC BUY
  ERROR    line 1   NEW takes 7 arguments:  NEW <orderid> <clientid> <symbol> <BUY|SELL> <LIMIT|MARKET|IOC> <price> <qty>

>>> CANCEL abc ACC
  ERROR    line 2   order id must be a positive integer, got "abc"

>>> NEW 9 9 ACC BUY LIMIT abc 10
  ERROR    line 3   price must be a decimal number, got "abc"
```

### 6. Snapshot and recovery

`SNAPSHOT` writes the live book to a file; `RESTORE` replaces it with the file's contents.

```
>>> NEW 30 9001 ACC BUY LIMIT 99.50 100
>>> NEW 31 9002 ACC BUY LIMIT 99.50 50
>>> NEW 32 9003 ACC SELL LIMIT 100.00 80
>>> SNAPSHOT ACC /tmp/acc.snap
  SNAPSHOT ACC        -> /tmp/acc.snap

>>> CANCEL 30 ACC                              <- now wreck the book
>>> CANCEL 32 ACC
>>> BOOK ACC
  BOOK     ACC
           ------------------
      BID     99.5000 x    50

>>> RESTORE ACC /tmp/acc.snap
  RESTORE  ACC        <- /tmp/acc.snap
>>> BOOK ACC
  BOOK     ACC
      ASK    100.0000 x    80                  <- all three orders are back
           ------------------
      BID     99.5000 x   150

>>> NEW 33 9004 ACC SELL LIMIT 99.50 10
  ACK      #33    ACC        SELL LIMIT     99.5000 x    10
  TRADE    ACC           99.5000 x    10   taker #33  maker #30   <- and in their original queue order
```

The file is plain text, so you can read or edit it:

```
SYMBOL ACC
ORDER 30 9001 B 99.5000 100 100 52160187291643
ORDER 31 9002 B 99.5000 50 50 52160589086651
ORDER 32 9003 S 100.0000 80 80 52160990708090
END
```

Fields are `id`, `client`, side, price, original quantity, remaining quantity, timestamp.

### 7. Scripting it

`data/sample_input.txt` is a complete scripted session; `data/sample_output.txt` is its exact
output, regenerated with:

```
./build/fastmatch data/sample_input.txt > data/sample_output.txt
```

The output is byte-for-byte reproducible, which makes it usable as a regression fixture:

```
./build/fastmatch data/sample_input.txt | diff - data/sample_output.txt && echo OK
```

---

## Requirements coverage

Every requirement from the specification, where it is implemented, and the test that holds it in
place. `tests/test_engine.cpp` is 121 assertions across 25 cases; run them with
`ctest --test-dir build --output-on-failure`.

### Functional

| Requirement | Implementation | Test |
|---|---|---|
| Multiple symbols, independent books | `CMatchingEngine` lane per symbol | `TestEngineMultiSymbolIsolation` |
| Limit order | `COrderBook::Add`, remainder rests | `TestPartialFillRests`, `TestNoCrossNoTrade` |
| Market order | price ignored, remainder dropped | `TestMarketOrder`, `TestEngineMarketAndIoc` |
| IOC order | matches, remainder dropped | `TestIocOrder`, `TestEngineMarketAndIoc` |
| Cancel order | `COrderBook::Cancel` | `TestCancel`, `TestCancelCompletedOrder` |
| Modify order | `COrderBook::Modify` | `TestModifyQtyDown/QtyUp/PriceResetsPriority`, `TestModifyCanTrade` |
| BUY / SELL sides | `ESide` | `TestPricePriority`, `TestAskSidePriority` |
| Order fields incl. remaining qty and ns timestamp | `tagOrder`, stamped in `Submit` | `TestEngineStampsOrderFields` |
| Globally unique order ids | sharded registry in `CMatchingEngine` | `TestEngineValidation`, `TestDuplicateInBook` |
| Price-time priority | ordered `std::map` + FIFO per level | `TestTimePriority`, `TestPricePriority`, `TestAskSidePriority` |
| Trade price = resting order's price | `COrderBook::MatchAgainst` | `TestPricePriority`, `TestAskSidePriority` |
| Partial / multiple / complete fills | `COrderBook::MatchAgainst` | `TestPartialFillRests`, `TestMarketOrder`, `TestTimePriority` |
| Price modification resets time priority | cancel + re-add with new timestamp | `TestModifyPriceResetsPriority` |
| Quantity decrease retains priority | in-place mutation | `TestModifyQtyDownKeepsPriority` |
| Quantity increase resets priority | cancel + re-add | `TestModifyQtyUpResetsPriority` |
| Cancelling a completed order is ignored | `Cancel` returns `UNKNOWN_ORDER` | `TestCancelCompletedOrder` |

### Additional

| Requirement | Implementation | Test |
|---|---|---|
| Self-trade prevention | skip-and-continue in `MatchAgainst` | `TestSelfTradePrevention` |
| Multi-symbol order books | one `COrderBook` per lane | `TestEngineMultiSymbolIsolation` |
| Market data after every book change | `SetMarketDataSink`, called in `Process` | CLI `MD` lines in `data/sample_output.txt` |
| Complete order book snapshots | `COrderBook::SaveSnapshot` | `TestSnapshotRoundTrip`, `TestEngineSnapshotRecovery` |
| Snapshot recovery | `COrderBook::LoadSnapshot` | `TestSnapshotRoundTrip` (priority preserved), `TestEngineSnapshotRecovery` |
| Execution logging | `SetTradeSink`; CLI `--log FILE` | `TestEngineMarketAndIoc` (trade counts), `data/sample_execution.log` |
| Proper error handling | `EStatus` on every path, no exceptions | see the table below |

### Error handling

Every status is asserted by a test; the CLI prints the code with a plain-English reason.

| Invalid request | Status | Test |
|---|---|---|
| Duplicate order id | `DUPLICATE_ORDER_ID` | `TestEngineValidation`, `TestDuplicateInBook` |
| Invalid price (zero or negative) | `INVALID_PRICE` | `TestEngineValidation`, `TestModifyErrors` |
| Invalid quantity (zero) | `INVALID_QUANTITY` | `TestEngineValidation`, `TestModifyErrors` |
| Unknown symbol | `UNKNOWN_SYMBOL` | `TestEngineValidation`, `TestEngineSnapshotRecovery` |
| Invalid order type | `INVALID_ORDER_TYPE` | `TestEngineInvalidOrderType` |
| Cancelling an unknown order | `UNKNOWN_ORDER` | `TestCancel`, `TestEngineValidation` |
| Modifying an unknown order | `UNKNOWN_ORDER` | `TestModifyErrors`, `TestEngineValidation` |
| Order book at capacity | `BOOK_FULL` | `TestBookFull` |

### Deliverables

| Deliverable | Where |
|---|---|
| Complete C++20 source | `include/`, `src/`, `tests/` |
| CMakeLists.txt | `CMakeLists.txt` — one configure/build, no network, no external dependencies |
| Overall architecture | [Architecture](#architecture) |
| Data structures used | [Data structures](#data-structures) |
| Time and space complexity | [Complexity](#complexity) |
| Threading model | [Threading model](#threading-model) |
| Design decisions and trade-offs | [Design decisions and trade-offs](#design-decisions-and-trade-offs) |
| Unit tests covering edge cases | `tests/test_engine.cpp`, run by CTest |
| Benchmark: orders/sec, mean, P50, P75, P90, P99, max | `src/benchmark.cpp`, [Benchmark](#benchmark) |
| Sample input and output files | `data/sample_input.txt`, `data/sample_output.txt`, `data/sample_execution.log`, `data/sample_benchmark.txt` |

---

## Benchmark

```
fastmatch_bench [--threads N] [--symbols M] [--orders K] [--rate ORDERS_PER_SEC]
```

All commands are generated before the clock starts, so the timed section has no RNG and no
allocation. Each command carries a pointer to its own latency slot; the matching thread writes
`processed_time − enqueue_time` into it. Latency therefore includes queueing, which is what a
client actually experiences.

Measured on 8 cores (WSL2, g++ 13.3, `-O2`) on an **otherwise idle machine**, 90 % limit / 5 %
IOC / 5 % market, prices in a 2-point band so roughly 80 % of orders trade:

| | saturation (unpaced) | paced at 1 M orders/sec |
|---|---|---|
| config | 2 producers, 4 symbols, 1 M orders | 2 producers, 4 symbols, 500 K orders |
| orders processed / sec | **3 361 846** | 999 708 |
| mean latency | 5.04 µs | 5.95 µs |
| P50 | 0.68 µs | **0.57 µs** |
| P75 | 1.02 µs | **0.72 µs** |
| P90 | 3.62 µs | **0.99 µs** |
| P99 | 110.90 µs | **72.45 µs** |
| maximum | 489.28 µs | 3 678.95 µs |

Read the two columns as two different questions. Unpaced answers *how many orders per second can
this engine absorb* — producers outrun the matchers, queues fill, and the latency column is mostly
queueing delay. Paced answers *what does a request cost when the engine is not saturated*.

The remaining tail (P99 in the tens of µs, an occasional millisecond maximum) is scheduler noise,
not matching work: with spinning matching threads, any preemption parks a whole symbol for a
scheduling quantum. Raising `symbols` past the core count makes it much worse — 4 producers +
8 symbols on 8 cores pushes P99 to ~3 ms at the same throughput. Pinning matching threads to dedicated cores is the standard fix
and the next thing to do if the tail matters.

**Free cores are part of the configuration, not a nicety.** Repeating the identical runs on the
same box with a load average of ~4 (background services, nothing to do with the engine) drops
saturation throughput from 3.4 M to **1.0 M orders/sec** and pushes the paced P90 from 1 µs into
the millisecond range. Spin-waiting buys wake-up latency by assuming the core is there; when it is
not, the symbol simply stops until it is rescheduled. Expect the table above to reproduce only on
a quiet machine, and treat a busy host as the condition that argues for condition variables or
core pinning.

`data/sample_benchmark.txt` holds both runs verbatim.

---

## Design decisions and trade-offs

**`std::map` for price levels, not a flat price ladder.** An array indexed by
`(price − base) / tick` gives O(1) instead of O(log P), which is the usual production choice — but
it needs a bounded price range per symbol, pre-sized memory, and re-basing logic when the market
moves outside the band. With P in the hundreds, `log P` is ~8 comparisons on a hot cache line.
The ladder is the first optimisation to reach for if profiling ever justifies the extra machinery.

**Pool + intrusive list instead of `std::list<tagOrder>` per level.** The obvious implementation
allocates a node per order and stores `list::iterator` in the id map. The pool version costs about
forty extra lines and buys zero allocations on the order path, better locality, and 4-byte links
instead of 8-byte pointers. The ceiling is that a book is capacity-bounded: a full pool rejects
new orders with `BOOK_FULL` rather than reallocating mid-match (reallocating would invalidate
every index in flight).

**Spin + yield instead of a condition variable.** Wake-up latency is the point of this design. The
cost is a hot core per symbol, which is why the README keeps repeating that thread count should
not exceed core count. A condvar is the right swap if most symbols are idle most of the time.

**Sharded id registry.** Order ids must be globally unique, which is inherently cross-symbol
state. One mutex would serialise every producer; 64 shards make the collision rate negligible
while staying a dozen lines of code. Ids are never released — an id that has been used is used
forever, which is what "globally unique" has to mean.

**Text snapshots.** Slower and larger than a binary dump, but readable, diffable, and trivially
verifiable in a test. A production engine would write binary and checksum it.

**Validation on the producer thread.** Rejections for malformed requests never consume queue slots
or matching-thread time, and the caller gets an immediate answer instead of waiting for a round
trip.

**No allocation on the matching path.** The trade vector is reused across commands, orders live in
the pool, and commands are copied by value into a preallocated ring. The only allocations at
steady state come from `std::map` node insertion when a brand-new price level appears.

---

## Tests

`ctest --test-dir build --output-on-failure` — 121 assertions across 25 cases:

**Matching** — price-time priority within a level, best-price priority on both sides,
trade-at-resting-price, partial fill resting the remainder, no-cross-no-trade, market sweeping
multiple levels, market on an empty book, IOC cancelling its remainder, self-trade
skip-and-continue.

**Order lifecycle** — cancel, double cancel, cancel of a completed order, cancel of an unknown id,
modify quantity down keeping priority, modify quantity up losing it, modify price losing it,
modify that trades immediately, modify errors.

**Engine** — all eight `EStatus` values including `INVALID_ORDER_TYPE` and `BOOK_FULL`, every
required order field stamped on acceptance (symbol, remaining quantity, nanosecond timestamp,
market orders carrying no price), MARKET and IOC never resting through the engine, multi-symbol
isolation, and a 4-producer concurrency test asserting every resting order is consumed exactly
once.

**Recovery** — snapshot round trip preserving depth *and* time priority, and a snapshot written by
one engine restored into another.

The suite is also clean under ThreadSanitizer:

```
g++ -std=c++20 -O1 -g -fsanitize=thread -Iinclude \
    src/OrderBook.cpp src/MatchingEngine.cpp tests/test_engine.cpp -o tsan_tests
setarch -R ./tsan_tests        # setarch only needed on WSL, where TSAN dislikes the ASLR layout
```
