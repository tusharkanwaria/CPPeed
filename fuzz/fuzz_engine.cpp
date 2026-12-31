// The trading engine (market maker) on arbitrary event streams: market data for any
// order id and instrument (including ones out of range), execution reports for its own
// orders and for orders it never sent, staleness, snapshots, resets and kills. Market
// data prices and quantities are mostly plausible and sometimes extreme (a corrupted
// packet); execution reports carry plausible values in any order and combination (the
// venue is the source of truth for fills, so their magnitudes are not second-guessed). Beyond memory
// safety and undefined behaviour (run under ASan/UBSan), checks after every event:
//  * the incrementally kept PnL equals the sum recomputed from scratch;
//  * every new order it sends has a positive price and quantity within its own limits;
//  * after a kill, it sends no new orders.
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <vector>
#include "cpeed/engine.hpp"

using namespace cpeed;

namespace {

std::uint16_t u16(const std::uint8_t* p) { return static_cast<std::uint16_t>(p[0] | p[1] << 8); }

bool is_exec(EventType t) {
    return t == EventType::Ack || t == EventType::Fill || t == EventType::Cancelled || t == EventType::Rejected ||
           t == EventType::CancelRejected;
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    EngineConfig cfg;
    cfg.instruments = 2;  // enough for anything cross-instrument; each book is ~200 KB to set up per input
    auto engine = std::make_unique<Engine>(cfg);
    const RiskLimits limits = cfg.risk;
    std::vector<OrderRequest> sent;
    bool killed = false;
    auto send = [&](const OrderRequest& r) {
        if (r.type == RequestType::New) {
            if (r.price <= 0 || r.qty <= 0 || r.qty > limits.max_order_qty) std::abort();
            if (killed) std::abort();
        }
        sent.push_back(r);
    };
    constexpr std::size_t kRecord = 12;
    constexpr int kTypes = static_cast<int>(EventType::Trade) + 1;
    Nanos ts = 0;
    for (std::size_t off = 0; off + kRecord <= size; off += kRecord) {
        const std::uint8_t* r = data + off;
        InputEvent e{};
        e.type = static_cast<EventType>(r[0] % kTypes);
        e.instrument = static_cast<InstrumentId>(r[1] % (cfg.instruments + 1));  // one past the end too
        e.side = (r[2] & 1) ? Side::Sell : Side::Buy;
        e.flags = (r[2] >> 1) & 3;  // kMoreInBatch, kTakerFill
        ts += r[3];
        e.ts = ts;
        const std::uint16_t a = u16(r + 4), b = u16(r + 6), c = u16(r + 8), d = u16(r + 10);
        e.price = 10'000 + static_cast<std::int16_t>(a) / 16;
        e.qty = b % 300;
        e.leaves = c % 300;
        if ((r[2] & 0x40) && !is_exec(e.type)) {  // extreme market data now and then (reports: plausible values)
            e.price = static_cast<Price>(static_cast<std::uint64_t>(a) * 0x9E3779B97F4A7C15ull);
            e.qty = static_cast<Qty>(static_cast<std::uint64_t>(b) * 0xC2B2AE3D27D4EB4Full);
            e.leaves = static_cast<Qty>(static_cast<std::uint64_t>(c) << 40);
        }
        if (is_exec(e.type) && !sent.empty() && !(d & 0x8000)) {
            const OrderRequest& o = sent[d % sent.size()];
            e.id = o.cl_id;  // a report for an order we sent
            e.instrument = o.instrument;
            e.side = o.side;
        } else {
            e.id = (r[2] & 0x20) ? d : d % 64 + 1;  // public order ids: a few, so they collide
        }
        e.seq = d;
        if (e.type == EventType::Kill) killed = true;
        engine->on_event(e, send);
        if (engine->pnl() != engine->pnl_recomputed()) std::abort();
    }
    return 0;
}
