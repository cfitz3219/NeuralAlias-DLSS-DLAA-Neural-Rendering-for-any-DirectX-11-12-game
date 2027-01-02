#pragma once
#include <algorithm>
#include <cstdint>
#include <vector>
#include <map>

namespace na::j2 {
// A reader can follow a later lighting image only if its final writer
// used a same-view image from the same scene and depth, with an observed
// write-to-read interval. Mirrored occurrences are proved separately.
template<class Operations, class View, class Writer, class HasGap>
uint64_t LightingPeer(const Operations& ops, size_t reader, uint64_t scene, uint64_t depth,
                      const View& input, Writer writer, HasGap has_gap)
{
    const size_t light = writer(input.id, reader);
    if (light >= reader || light != writer(input.id, ops.size()) || has_gap(light, reader)) return 0;
    const auto& op = ops[light];
    if (op.paired_depth != depth || !op.direct || !op.reflected || op.inferred || op.heap_indexing || op.late) return 0;
    uint64_t peer = 0;
    for (const auto& base : op.in) {
        if (!base.whole || !input.whole || base.id == input.id || base.w != input.w || base.h != input.h ||
            base.vfmt != input.vfmt || (input.id != scene && base.id != scene)) continue;
        const auto base_writer = writer(base.id, light);
        if (base_writer >= light || ops[base_writer].paired_depth != depth || has_gap(base_writer, light)) continue;
        if (peer && peer != base.id) return 0;
        peer = base.id;
    }
    return peer;
}

// CPU-only recording evidence; never retains game objects or waits for the GPU.
// A read binding is an insertion candidate, not proof of an AA/tonemap shader.
// Operation kinds (P4-0D consumer anchor). Op::Unknown events are classified from
// the legacy fields: write -> draw write, pipeline UINT64_MAX -> barrier, pipeline 0
// -> copy read, otherwise a graphics read.
enum class Op : uint8_t {
    Unknown = 0, DrawWrite, ClearWrite, CopyWrite,  // writes
    Barrier,                                        // RT -> read transition (not a consumer)
    GraphicsRead, ComputeRead, CopyRead,            // actual consumers
    DerivedRead,                                    // read of a texture copied from the colour this frame (lineage only)
    GraphicsEntry, ComputeEntry, IndirectGraphicsEntry, IndirectComputeEntry,
    FullViewClear // ClearWrite covering every pixel in the bound view
};
struct InsertionEvent {
    uint64_t resource = 0, destination = 0, pipeline = 0;
    bool write = false;
    Op op = Op::Unknown;
    uint64_t root = 0;      // structural hash of the consumer's root-signature layout (0 = unknown / copy)
    // Role-class inputs of a consumer.
    uint32_t dst_w = 0, dst_h = 0, dst_fmt = 0; // destination texture (0 = unknown / buffer)
    uint8_t color_srvs = 0;  // descriptors of the scene colour in the bound tables
    uint8_t view_srvs = 0;   // other view-sized textures read alongside (history etc.)
    bool with_depth = false; // write: the selected scene depth was bound (scene content, not reuse)
    uint64_t recording=0,operation=0;
    uint32_t barrier=0;
    // Entry context (2026-11-06, SE5 40 s bursts): where this entry sits in its own recording.
    // Bit 4 = the colour was written earlier in this recording; bits 0-3 = which entry of the
    // colour since that write (or since the recording began), this one included, capped at 15.
    // The same consumer PSO can be an intermediate entry in one shape and the terminal one in
    // another (lists merged vs split); the context keeps the two occurrences apart.
    uint32_t context=0;
    uint64_t producer=0;   // entry: pipeline of the colour's last write in this recording (0 = none)
    uint32_t repeat=1;     // writes / lineage reads: how many in a row this event stands for
};
inline uint32_t EntryContext(bool written_in_recording, uint32_t ordinal)
{
    return (written_in_recording ? 16u : 0u) | (ordinal > 15u ? 15u : ordinal);
}
inline Op ClassifyOp(const InsertionEvent& e)
{
    if (e.op == Op::FullViewClear) return Op::ClearWrite;
    if (e.op != Op::Unknown) return e.op;
    if (e.write) return Op::DrawWrite;
    if (e.pipeline == UINT64_MAX) return Op::Barrier;
    return e.pipeline ? Op::GraphicsRead : Op::CopyRead;
}
inline bool IsConsumer(Op op) { return op == Op::GraphicsRead || op == Op::ComputeRead || op == Op::CopyRead; }
inline bool IsEntry(Op op) { return op == Op::GraphicsEntry || op == Op::ComputeEntry || op == Op::IndirectGraphicsEntry || op == Op::IndirectComputeEntry; }

// P4-0D (the PostEntryPSO, with the corrections): the first ACTUAL consumer of
// the selected colour after its final write in a recording, learned from completed,
// submitted recordings and matched in a later one. A predictor, not an invariant.
struct ConsumerSignature {
    enum Mode : uint8_t {
        None = 0,
        UniqueConsumer = 1,   // its shader PSO never read the colour earlier in the recording
        ProducerConsumer = 2, // shared PSO, but the (final producer, consumer) pair never occurred earlier
        CopyDestination = 3,  // copy/resolve consumer: no PSO; its destination never received an earlier copy
        Legacy = 4            // ambiguous: fall back to the existing boundary matcher
    };
    Mode mode = None;
    Op op = Op::Unknown;
    uint64_t consumer_pso = 0, consumer_root = 0, destination = 0, producer_pso = 0;
    const char* why = "no consumer of the colour after its final write";
};
// The latest event of a recording, as seen at a live trigger.
struct LiveConsumer {
    bool valid = false;        // the latest event is an actual consumer of the colour
    bool after_write = false;  // a write of the colour precedes it in this recording
    Op op = Op::Unknown;
    uint64_t pso = 0, root = 0, destination = 0, producer_pso = 0;
    uint32_t since_write = 0;  // consumers since the last write, this one included
    InsertionEvent raw;        // the event itself (role-class inputs)
    bool barrier = false;      // the latest event is a RT -> read transition (producer_pso/after_write filled)
    bool has_prior = false;    // barrier: an actual consumer of the colour earlier in this recording
    InsertionEvent prior;      // ...the latest such consumer (barrier context)
};
inline const char* ModeName(ConsumerSignature::Mode m)
{
    switch (m) {
    case ConsumerSignature::UniqueConsumer: return "unique-consumer";
    case ConsumerSignature::ProducerConsumer: return "producer+consumer";
    case ConsumerSignature::CopyDestination: return "copy-destination";
    case ConsumerSignature::Legacy: return "legacy-boundary";
    default: return "none";
    }
}
// nullptr = matches; else the name of the failing predicate. Legacy/None never match here.
inline const char* MatchConsumer(const ConsumerSignature& sig, const LiveConsumer& live)
{
    if (sig.mode == ConsumerSignature::None || sig.mode == ConsumerSignature::Legacy) return "no consumer signature";
    if (!live.valid) return "not a consumer";
    if (!live.after_write) return "no scene write before it";
    if (live.op != sig.op) return "different consumer operation";
    if (sig.mode == ConsumerSignature::CopyDestination)
        return live.destination == sig.destination ? nullptr : "different copy destination";
    if (live.pso != sig.consumer_pso) return "different consumer pipeline";
    if (sig.consumer_root && live.root && live.root != sig.consumer_root) return "different consumer root signature";
    if (sig.mode == ConsumerSignature::ProducerConsumer && live.producer_pso != sig.producer_pso) return "different final producer";
    return nullptr;
}
struct InsertionDecision {
    uint32_t candidates = 0, final_candidate = 0, writes = 0;
    uint32_t all_reads = 0;
    uint32_t transitions = 0, final_transition = 0;
    uint64_t destination = 0, pipeline = 0;
    uint64_t boundary_writer = 0;
    uint32_t writer_occurrence = 0;
    uint32_t derived_reads = 0; // reads of textures copied from the colour this frame
    bool consumed_after_last_write = false;
    bool cleared_full_view = false;
    bool truncated = false;       // the recording did not fit: nothing above was judged
    bool states_unknown = false;  // the list's barriers did not fit (or named no resource)
};
inline uint64_t BoundarySignature(const InsertionDecision& d)
{
    if (!d.final_candidate) return 0;
    uint64_t signature = 1469598103934665603ull;
    for (uint64_t part : {d.boundary_writer, static_cast<uint64_t>(d.writer_occurrence), d.destination, d.pipeline})
        signature = (signature ^ part) * 1099511628211ull;
    return signature;
}

struct LearnedInsertion {
    uint64_t color = 0, depth = 0;
    InsertionDecision decision;
};

inline bool MatchesBoundary(const LearnedInsertion& learned, uint64_t color, uint64_t depth,
                            const InsertionDecision& current) {
    const auto& d = learned.decision;
    if (!d.final_candidate || learned.color != color || learned.depth != depth ||
        current.destination != d.destination || current.pipeline != d.pipeline) return false;
    if (d.final_transition && d.boundary_writer)
        return current.boundary_writer == d.boundary_writer && current.writer_occurrence == d.writer_occurrence;
    if (d.final_transition) return current.final_transition == d.final_transition;
    return current.candidates == d.final_candidate;
}

inline const LearnedInsertion* FindBoundary(const LearnedInsertion& previous, const LearnedInsertion* delivered,
                                             int count, uint64_t color, uint64_t depth, const InsertionDecision& current) {
    if (MatchesBoundary(previous, color, depth, current)) return &previous;
    for (int i = 0; i < count; ++i)
        if (MatchesBoundary(delivered[i], color, depth, current)) return &delivered[i];
    return nullptr;
}

// A write or an actual consumer of the selected colour, in recording order (frame labelling).
struct ColorEvent {
    bool write = false;
    Op op = Op::Unknown;
    bool with_depth = false;   // write with the scene depth bound
    InsertionEvent raw;        // the consumer's class inputs (consumers only)
    uint64_t producer = 0;     // consumer/barrier: pipeline of the preceding write in this recording
    bool list_start = false;   // first event of a recording (frame sequences span several lists)
    uint32_t repeat = 1;       // writes in a row this event stands for
};

// Work backwards from the first actual read of the final scene version.
// A barrier can end the producer list, but it cannot consume a picture.
inline const ColorEvent* SeparateSceneReader(const std::vector<ColorEvent>& events, uint64_t* producer = nullptr)
{
    bool crossed_list = false;
    const ColorEvent* reader = nullptr;
    for (auto i = events.rbegin(); i != events.rend(); ++i) {
        if (i->write) {
            if (!crossed_list || !i->with_depth) return nullptr;
            if (producer) *producer = i->producer;
            return reader;
        }
        if (IsConsumer(i->op)) {
            reader = &*i;
            crossed_list = false;
        } else if (reader && crossed_list && IsEntry(i->op)) {
            // This recording could already have forwarded the output by
            // a binding we could not trace. Do not nominate a later read.
            reader = nullptr;
        }
        crossed_list |= i->list_start;
    }
    return nullptr;
}
// What one later list of a submission says about a scene ending placed before it:
//  +1 the scene continues (a draw into the colour before the picture is copied onward),
//  -1 the picture is copied onward here (anything later reuses the texture; stop looking),
//   0 neither (empty, readers only, clears): keep looking in the next list.
// The same meaning of "continues" as LabelFrame.
inline int SceneTailVerdict(const std::vector<ColorEvent>& events) {
    for (const auto& e : events) {
        if (!e.write && e.op == Op::CopyRead) return -1;
        if (e.write && e.op == Op::DrawWrite) return 1;
    }
    return 0;
}
class InsertionTrace {
public:
    // Events kept per recording. What it protects is memory and the time of the walks below; a run
    // of draws into one texture costs one event, so the number of draws does not reach it.
    static constexpr size_t kMaxEvents = 8192;
    void Reset() { events_.clear(); complete_ = true; latest_ = {}; }
    bool Complete() const { return complete_; }
    // Context of an entry about to be added (see InsertionEvent::context / producer).
    void SetEntryContext(InsertionEvent& entry) const {
        uint32_t ordinal = 1;
        bool written = false;
        entry.producer = 0;
        for (size_t i = events_.size(); i-- > 0;) {
            const auto& p = events_[i];
            if (p.resource != entry.resource) continue;
            if (p.write) { written = true; entry.producer = p.pipeline; break; }
            if (IsEntry(p.op)) ++ordinal;
        }
        entry.context = EntryContext(written, ordinal);
    }
    // Returns true when this event is the first that did not fit.
    bool Add(const InsertionEvent& event) {
        latest_ = event;
        if (Merge(event)) return false;
        if (events_.size() >= kMaxEvents) { const bool first = complete_; complete_ = false; return first; }
        events_.push_back(event);
        return false;
    }
    InsertionDecision Analyze(uint64_t color) const {
        InsertionDecision result;
        result.truncated = !complete_;
        if (!complete_ || !color) return result;
        uint64_t writer = 0;
        std::map<uint64_t, uint32_t> writer_reads;
        for (const auto& event : events_) {
            if (event.resource != color) continue;
            if (IsEntry(event.op)) continue; // operation evidence is not proof of a resource read
            if (event.op == Op::DerivedRead) { result.derived_reads += event.repeat; continue; } // lineage only
            if (!event.write) ++result.all_reads;
            if (!event.write && event.pipeline == UINT64_MAX) ++result.transitions;
            if (event.write) {
                writer = event.pipeline;
                result.cleared_full_view |= event.op == Op::FullViewClear;
                result.writes += event.repeat;
                result.consumed_after_last_write = false;
                result.final_candidate = 0; // later geometry invalidates earlier reads
                result.final_transition = 0;
                result.destination = result.pipeline = 0;
                result.boundary_writer = 0;
                result.writer_occurrence = 0;
            } else if (result.writes && event.destination != color) {
                if (IsConsumer(ClassifyOp(event))) result.consumed_after_last_write = true;
                const uint32_t occurrence = event.pipeline == UINT64_MAX ? ++writer_reads[writer] : 0;
                ++result.candidates;
                // First downstream read after the LAST scene write, not last read:
                // later reads can already be HUD/compositing on processed content.
                if (!result.final_candidate) {
                    result.final_candidate = result.candidates;
                    result.final_transition = event.pipeline == UINT64_MAX ? result.transitions : 0;
                    result.destination = event.destination;
                    result.pipeline = event.pipeline;
                    result.boundary_writer = writer;
                    result.writer_occurrence = occurrence;
                }
            }
        }
        return result;
    }
    ConsumerSignature AnalyzeConsumer(uint64_t color) const {
        ConsumerSignature sig;
        if (!complete_ || !color) { sig.why = complete_ ? "no colour" : "trace truncated"; return sig; }
        int last_write = -1;
        for (int i = 0; i < static_cast<int>(events_.size()); ++i)
            if (events_[i].resource == color && events_[i].write) last_write = i;
        if (last_write < 0) { sig.why = "the colour was not written in this recording"; return sig; }
        const InsertionEvent* first = nullptr;
        for (size_t i = static_cast<size_t>(last_write) + 1; i < events_.size() && !first; ++i) {
            const auto& e = events_[i];
            if (e.resource == color && !e.write && IsConsumer(ClassifyOp(e)) && e.destination != color) first = &e;
        }
        if (!first) return sig; // only barriers / nothing after the final write
        sig.op = ClassifyOp(*first);
        sig.consumer_pso = sig.op == Op::CopyRead ? 0 : first->pipeline;
        sig.consumer_root = first->root;
        sig.destination = first->destination;
        sig.producer_pso = events_[static_cast<size_t>(last_write)].pipeline;
        // Earlier consumers (before the final write), each with the producer that preceded it.
        bool same_consumer = false, same_pair = false, same_copy = false;
        uint64_t writer = 0;
        for (int i = 0; i < last_write; ++i) {
            const auto& e = events_[static_cast<size_t>(i)];
            if (e.resource != color) continue;
            if (e.write) { writer = e.pipeline; continue; }
            const Op op = ClassifyOp(e);
            if (!IsConsumer(op) || e.destination == color || op != sig.op) continue;
            if (op == Op::CopyRead) { same_copy |= e.destination == sig.destination; continue; }
            if (e.pipeline == sig.consumer_pso) {
                same_consumer = true;
                same_pair |= writer == sig.producer_pso;
            }
        }
        if (sig.op == Op::CopyRead) {
            sig.mode = same_copy ? ConsumerSignature::Legacy : ConsumerSignature::CopyDestination;
            sig.why = same_copy ? "copy consumer repeats an earlier copy to the same destination" : "copy consumer";
        } else if (!sig.consumer_pso || sig.consumer_pso == UINT64_MAX) {
            sig.mode = ConsumerSignature::Legacy;
            sig.why = "consumer pipeline unknown";
        } else if (!same_consumer) {
            sig.mode = ConsumerSignature::UniqueConsumer;
            sig.why = "consumer pipeline never read the colour earlier";
        } else if (sig.producer_pso && !same_pair) {
            sig.mode = ConsumerSignature::ProducerConsumer;
            sig.why = "consumer pipeline also read mid-scene; final producer distinguishes it";
        } else {
            sig.mode = ConsumerSignature::Legacy;
            sig.why = "consumer pipeline and producer both repeat mid-scene (ambiguous)";
        }
        return sig;
    }
    LiveConsumer Live(uint64_t color) const {
        LiveConsumer live;
        if (!complete_ || !color || events_.empty()) return live;
        const auto& e = latest_; // not events_.back(): a merged write or lineage read came after that one
        if (e.resource != color || e.write) return live;
        live.op = ClassifyOp(e);
        if (live.op == Op::Barrier) {
            live.barrier = true;
            live.raw = e;
            for (size_t i = events_.size(); i-- > 0;) {
                const auto& p = events_[i];
                if (p.resource != color) continue;
                if (p.write && !live.after_write) { live.after_write = true; live.producer_pso = p.pipeline; }
                if (!p.write && IsConsumer(ClassifyOp(p)) && p.destination != color) { live.has_prior = true; live.prior = p; break; }
            }
            return live;
        }
        if (!IsConsumer(live.op) || e.destination == color) return live;
        live.valid = true;
        live.raw = e;
        live.pso = live.op == Op::CopyRead ? 0 : e.pipeline;
        live.root = e.root;
        live.destination = e.destination;
        for (size_t i = events_.size(); i-- > 0;) {
            const auto& p = events_[i];
            if (p.resource != color) continue;
            if (p.write) { live.after_write = true; live.producer_pso = p.pipeline; break; }
            if (IsConsumer(ClassifyOp(p)) && p.destination != color) ++live.since_write;
        }
        return live;
    }
    // Writes and actual consumers of the colour (barriers and lineage reads omitted).
    // Returns false when the trace is truncated (the caller must treat the frame as unknown).
    bool ColorEvents(uint64_t color, std::vector<ColorEvent>& out) const {
        if (!complete_ || !color) return complete_;
        uint64_t producer = 0;
        bool first = true;
        for (const auto& e : events_) {
            if (e.resource != color) continue;
            const Op op = ClassifyOp(e);
            if (e.write) {
                producer = e.pipeline;
                ColorEvent c;
                c.write = true; c.op = op; c.with_depth = e.with_depth; c.repeat = e.repeat;
                c.producer = producer;
                c.list_start = first; first = false;
                out.push_back(c);
            } else if ((IsConsumer(op) && e.destination != color) || op == Op::Barrier || IsEntry(op)) {
                ColorEvent c;
                c.op = op; c.raw = e; c.producer = producer;
                c.list_start = first; first = false;
                out.push_back(c);
            }
        }
        return true;
    }
private:
    // A draw into a texture that was last drawn into the same way adds nothing the readers use but its
    // count and its pipeline (the newest one is the producer), so it joins that event: a list of any
    // number of draws is recorded to its end. Looks back a few events only, enough for draws into
    // several targets at once. Reads and barriers of the texture end the run; lineage reads do not,
    // every reader skips them.
    bool Merge(const InsertionEvent& event) {
        const bool lineage = event.op == Op::DerivedRead;
        if (!lineage && !(event.write && event.op == Op::DrawWrite)) return false;
        const size_t stop = events_.size() > 16 ? events_.size() - 16 : 0;
        for (size_t i = events_.size(); i-- > stop;) {
            auto& p = events_[i];
            if (p.resource != event.resource) continue;
            if (lineage ? p.op == Op::DerivedRead : p.write && p.op == Op::DrawWrite && p.with_depth == event.with_depth) {
                p.pipeline = event.pipeline;
                p.repeat += event.repeat;
                return true;
            }
            const bool skipped = lineage ? p.write && p.op == Op::DrawWrite : p.op == Op::DerivedRead;
            if (!skipped) return false;
        }
        return false;
    }
    std::vector<InsertionEvent> events_;
    InsertionEvent latest_; // the last event given to Add, merged or not
    bool complete_ = true;
};
} // namespace na::j2
