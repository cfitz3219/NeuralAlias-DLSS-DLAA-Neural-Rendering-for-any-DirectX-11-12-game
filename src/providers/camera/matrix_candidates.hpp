// A6 bounded CPU snapshot analysis; structural hypotheses, never camera trust.
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

namespace na::camera {
using Matrix = std::array<double, 16>;
enum class Kind { Projection, RigidView, ViewProjection, InverseViewProjection };
enum class Layout { RowMajor, ColumnMajor };
enum class Sync { Unknown, AppSyncUnknown, IndependentlyVerified };
struct Snapshot {
    uint64_t session{}, epoch{}, submission{}, resource{}, content_version{}, base_offset{};
    Sync sync{Sync::Unknown};
    bool complete{}, lifetime_valid{};
    std::vector<uint8_t> bytes;
    bool constants{}; // the bytes are one constant block from its start: matrices only on its registers (kRegister)
};
struct Candidate {
    Kind kind{};
    Layout layout{};
    uint64_t byte_offset{};
    Matrix matrix{};
    double near_plane{}, far_plane{}, handedness{};
    bool reversed{};
    std::array<double, 3> position{};
    // C12: the candidate's inverse was found in the same snapshot (M x M' = I).
    // Engines that reconstruct positions from depth upload a camera matrix
    // together with its inverse; object constants rarely carry one.
    bool has_inverse_pair{};
    uint64_t inverse_byte_offset{};
};
struct Scan {
    std::vector<Candidate> candidates;
    bool unavailable{}, capacity_exceeded{}, partial_capture{};
    bool projection_overflow{}, rigid_overflow{}, combined_overflow{}, inverse_overflow{};
    uint32_t inverse_pairs{}; // candidates with a matching inverse (C12)
    Sync sync{Sync::Unknown};
};
// VARIANT: camera/register-grid
// A matrix in a shader's constant block always starts at a 16-byte register. Tested at every number instead, the last
// number of a view matrix and most of the projection after it pass for a camera that never moves (2026-12-22: it was
// chosen in DX11 in a block of view, projection and their product, before the real one). Stored by columns, the last
// register of the view and three of the projection pass the same way, on a register: see DropStraddling.
constexpr size_t kRegister = 16;
inline bool Known(uint64_t value) { return value && value!=UINT64_MAX; }
inline bool Near(double a, double b, double epsilon = 1e-5) { return std::abs(a-b) <= epsilon; }
inline bool Finite(const Matrix& m) {
    for (double v : m) if (!std::isfinite(v)) return false;
    return true;
}
inline bool Projection(const Matrix& m, Candidate& c) {
    if (!Finite(m) || m[0] <= 1e-6 || m[5] <= 1e-6 || m[0] > 1e5 || m[5] > 1e5 ||
        std::abs(m[2]) > 2 || std::abs(m[6]) > 2) return false;
    for (size_t index : {1u,3u,4u,7u,8u,9u,12u,13u,15u}) if (!Near(m[index],0)) return false;
    if (!Near(std::abs(m[14]),1) || std::abs(m[11]) <= 1e-12) return false;
    const double sign = m[14] > 0 ? 1.0 : -1.0;
    const double a = m[10]*sign, b = m[11];
    const bool reverse = b > 0;
    const double near_denominator = reverse ? 1-a : -a;
    const double far_denominator = reverse ? -a : 1-a;
    if (std::abs(near_denominator) < 1e-12) return false;
    const double near_plane = b/near_denominator;
    const double far_plane = std::abs(far_denominator) < 1e-12 ?
        std::numeric_limits<double>::infinity() : b/far_denominator;
    if (!std::isfinite(near_plane) || near_plane <= 0 || !(far_plane > near_plane)) return false;
    c.kind = Kind::Projection; c.matrix = m; c.handedness = sign;
    c.near_plane = near_plane; c.far_plane = far_plane; c.reversed = reverse;
    return true;
}
// The pattern of a perspective projection alone, whichever way its axes point (Projection asks for more).
inline bool ProjectionPattern(const Matrix& m) {
    if (!Finite(m) || std::abs(m[0]) <= 1e-6 || std::abs(m[5]) <= 1e-6 || std::abs(m[11]) <= 1e-12) return false;
    for (size_t index : {1u,3u,4u,7u,8u,9u,12u,13u,15u}) if (!Near(m[index],0)) return false;
    return Near(std::abs(m[14]),1);
}
// VARIANT: camera/lens-is-no-camera
// Games upload the lens alone beside the camera, each with its inverse. Where the lens turns the picture over it passes for
// a camera (Projection knows only the upright one) that looks straight ahead from the origin and never moves, and stored
// first it was taken for the camera. It stands in for one only where the game shows nothing better: some games upload
// nothing else, and a camera that is itself at rest on the axes has the same pattern, which its place then tells apart.
// Its inverse, read in the other layout, always passes as well (and in its own where the near plane is at 1): beside a lens
// it is no camera either.
inline bool LensAlone(const Matrix& m) {
    if (ProjectionPattern(m)) return true;
    if (!Finite(m) || std::abs(m[0]) <= 1e-6 || std::abs(m[5]) <= 1e-6 || std::abs(m[11]) <= 1e-12) return false;
    for (size_t index : {1u,2u,4u,6u,8u,9u,10u}) if (!Near(m[index],0)) return false;
    for (size_t index : {3u,7u,12u,13u}) if (!Near(m[index],0,.05)) return false; // an off-centre or jittered lens
    return Near(std::abs(m[14]),1,1e-3);
}

// When a lens may stand in for the camera, and how often a better one is looked for while it does.
class LensStandIn {
public:
    static constexpr uint64_t kAbsent = 4;    // pictures without the camera, bridged by its own movement, before a lens stands in
    static constexpr uint64_t kLookMost = 128;
    // Where a camera was read from. One that showed a real camera is believed when its matrix looks like a lens.
    struct Place {
        uint64_t slot = 0, size = 0, offset = 0;
        bool operator==(const Place& o) const { return slot == o.slot && size == o.size && offset == o.offset; }
    };
    bool IsLens(const Matrix& m, const Place& at) const { return LensAlone(m) && !(real_ && at == place_); }
    void TookReal(uint64_t frame, const Place& at) { real_ = true; place_ = at; frame_ = frame; wait_ = kAbsent; next_ = 0; standing_ = false; }
    void TookLens() { standing_ = true; }
    bool Standing() const { return standing_; } // the camera in use is a lens
    bool MayStandIn(uint64_t frame) const { return !real_ || standing_ || frame < frame_ || frame - frame_ > kAbsent; }
    // The camera in use is a lens: is this one of the pictures that look for a better one? Rarer each time nothing is found.
    bool Look(uint64_t frame)
    {
        if (frame == looked_) return true; // a second try of the same picture
        if (frame < next_ && next_ - frame <= kLookMost) return false;
        looked_ = frame;
        next_ = frame + wait_;
        wait_ = std::min(wait_ * 2, kLookMost);
        return true;
    }

private:
    Place place_{};
    uint64_t frame_ = 0, next_ = 0, looked_ = UINT64_MAX, wait_ = kAbsent;
    bool real_ = false, standing_ = false;
};

// VARIANT: camera/search-reaches-every-block
// A search reads a bounded number of a picture's blocks, best-ranked first. In a busy scene one place that is bound over and
// over fills that number by itself, and the camera's block, further back, was never read. A search that found nothing in the
// best-ranked ones therefore reads the blocks that carried the camera lately. After one that found nothing at all, the next
// gives the last kTurn of its places to a turn of the rest, and the one after reads the best-ranked ones again: every block is
// reached, and a search costs what it did (one that costs too much for long is stopped, core/referee_camera_search.hpp).
class SearchReach {
public:
    static constexpr size_t kRecent = 8, kTurn = 32;
    struct Address { uint64_t resource = 0, offset = 0; bool operator==(const Address& o) const { return resource == o.resource && offset == o.offset; } };
    void Found() { next_turn_ = false; }
    void Missed() { next_turn_ = !turn_; } // a whole search found no camera
    // How many of the best-ranked blocks this picture's search reads.
    size_t Ranked(size_t total, size_t cap, uint64_t frame)
    {
        if (frame != picture_) { picture_ = frame; turn_ = next_turn_; }
        return total <= cap ? total : turn_ && cap > kTurn ? cap - kTurn : cap;
    }
    void Carried(const Address& a) // this block held the camera
    {
        size_t i = 0;
        while (i < count_ && !(recent_[i] == a)) ++i;
        if (i == count_ && count_ < kRecent) ++count_;
        for (i = std::min(i, kRecent - 1); i > 0; --i) recent_[i] = recent_[i - 1];
        recent_[0] = a;
    }
    bool Recent(const Address& a) const { return std::find(recent_.begin(), recent_.begin() + count_, a) != recent_.begin() + count_; }
    // Which of `total` ranked blocks behind the first `cap` to read then. address(i) names block i.
    template<class AddressOf> std::vector<size_t> Beyond(size_t total, size_t cap, uint64_t frame, AddressOf address)
    {
        std::vector<size_t> out;
        if (total <= cap) return out;
        Ranked(total, cap, frame);
        for (size_t i = cap; i < total; ++i) if (Recent(address(i))) out.push_back(i);
        if (!turn_) return out;
        const size_t rest = total - cap, turn = std::min(rest, kTurn);
        if (frame != frame_) { frame_ = frame; from_ = next_; next_ += turn; }
        for (size_t k = 0; k < turn; ++k) {
            const size_t i = cap + (from_ + k) % rest;
            if (std::find(out.begin(), out.end(), i) == out.end()) out.push_back(i);
        }
        return out;
    }

private:
    std::array<Address, kRecent> recent_{};
    size_t count_ = 0, from_ = 0, next_ = 0;
    uint64_t frame_ = UINT64_MAX, picture_ = UINT64_MAX;
    bool turn_ = false, next_turn_ = false;
};
inline bool RigidView(const Matrix& m, Candidate& c) {
    if (!Finite(m) || !Near(m[12],0) || !Near(m[13],0) || !Near(m[14],0) || !Near(m[15],1)) return false;
    for (size_t a = 0; a < 3; ++a)
        for (size_t b = 0; b < 3; ++b) {
            double dot = 0;
            for (size_t j = 0; j < 3; ++j) dot += m[a*4+j]*m[b*4+j];
            if (!Near(dot,a == b ? 1.0 : 0.0,1e-4)) return false;
        }
    const double determinant = m[0]*(m[5]*m[10]-m[6]*m[9]) -
        m[1]*(m[4]*m[10]-m[6]*m[8]) + m[2]*(m[4]*m[9]-m[5]*m[8]);
    if (!Near(std::abs(determinant),1,1e-4)) return false;
    c.kind = Kind::RigidView; c.matrix = m; c.handedness = determinant > 0 ? 1 : -1;
    for (size_t j = 0; j < 3; ++j)
        c.position[j] = -(m[j]*m[3]+m[4+j]*m[7]+m[8+j]*m[11]);
    return true;
}
inline bool Invert(const Matrix& m,Matrix& inverse) {
    if(!Finite(m)) return false;
    double a[4][8]{};
    for(size_t r=0;r<4;++r) for(size_t col=0;col<4;++col) {a[r][col]=m[r*4+col];a[r][col+4]=r==col?1:0;}
    for(size_t col=0;col<4;++col) {
        size_t pivot=col;for(size_t r=col+1;r<4;++r) if(std::abs(a[r][col])>std::abs(a[pivot][col])) pivot=r;
        if(std::abs(a[pivot][col])<1e-10) return false;
        for(size_t k=0;k<8;++k) std::swap(a[pivot][k],a[col][k]);
        const auto divisor=a[col][col];for(double& v:a[col]) v/=divisor;
        for(size_t r=0;r<4;++r) if(r!=col) {const auto factor=a[r][col];for(size_t k=0;k<8;++k) a[r][k]-=factor*a[col][k];}
    }
    for(size_t r=0;r<4;++r) for(size_t col=0;col<4;++col) inverse[r*4+col]=a[r][col+4];
    return Finite(inverse);
}
// Perspective times a rigid transform has a unit projective direction, a
// parallel depth row, and orthogonal horizontal/vertical axes after removing
// off-axis terms. This rejects arbitrary invertible matrices. Object MVPs can
// also satisfy it: the result remains a hypothesis, never main-camera proof.
inline bool ViewProjection(const Matrix& m,Candidate& c) {
    if(!Finite(m)) return false;
    double norm=0;for(size_t j=0;j<3;++j) norm+=m[12+j]*m[12+j];
    if(!Near(norm,1,2e-3)) return false;
    double depth=0,xoffset=0,yoffset=0;
    for(size_t j=0;j<3;++j) {depth+=m[8+j]*m[12+j];xoffset+=m[j]*m[12+j];yoffset+=m[4+j]*m[12+j];}
    depth/=norm;xoffset/=norm;yoffset/=norm;
    if(std::abs(xoffset)>2 || std::abs(yoffset)>2) return false;
    std::array<double,3> x{},y{};double xx=0,yy=0,xy=0;
    for(size_t j=0;j<3;++j) {
        if(!Near(m[8+j],depth*m[12+j],2e-4*std::max(1.0,std::abs(depth)))) return false;
        x[j]=m[j]-xoffset*m[12+j];y[j]=m[4+j]-yoffset*m[12+j];
        xx+=x[j]*x[j];yy+=y[j]*y[j];xy+=x[j]*y[j];
    }
    if(xx<1e-8 || yy<1e-8 || xx>1e8 || yy>1e8 || std::abs(xy)>2e-3*std::sqrt(xx*yy)) return false;
    Matrix projection{std::sqrt(xx/norm),0,xoffset,0,0,std::sqrt(yy/norm),yoffset,0,0,0,depth,(m[11]-depth*m[15])/std::sqrt(norm),0,0,1,0};
    Candidate p{};if(!Projection(projection,p)) return false;
    c=p;c.kind=Kind::ViewProjection;c.matrix=m;
    const double tx=(m[3]-xoffset*m[15])/std::sqrt(xx),ty=(m[7]-yoffset*m[15])/std::sqrt(yy);
    for(size_t j=0;j<3;++j) c.position[j]=-(x[j]/std::sqrt(xx)*tx+y[j]/std::sqrt(yy)*ty+m[12+j]*m[15]);
    return true;
}
inline bool InverseViewProjection(const Matrix& m,Candidate& c) {
    // Perspective inverse has a zero in the third row's first three entries
    // only before view multiplication; general inverse VP needs full inversion.
    Matrix inverse{};if(!Invert(m,inverse) || !ViewProjection(inverse,c)) return false;
    c.kind=Kind::InverseViewProjection;c.matrix=m;return true;
}
// C12: A x B within `tol` of the identity (row-major storage).
inline bool IsInversePair(const Matrix& a,const Matrix& b,double tol=1.5e-2) {
    if(!Finite(a) || !Finite(b)) return false;
    for(size_t r=0;r<4;++r) for(size_t col=0;col<4;++col) {
        double v=0;for(size_t k=0;k<4;++k) v+=a[r*4+k]*b[k*4+col];
        if(!std::isfinite(v) || std::abs(v-(r==col?1.0:0.0))>tol) return false;
    }
    return true;
}
inline Matrix LoadMatrix(const std::vector<uint8_t>& bytes,size_t offset,Layout layout) {
    Matrix m{};
    for(size_t r=0;r<4;++r) for(size_t col=0;col<4;++col) {
        float v{};std::memcpy(&v,bytes.data()+offset+(layout==Layout::RowMajor ? r*4+col : col*4+r)*4,4);
        m[r*4+col]=v;
    }
    return m;
}
// Search the same 16-byte register grid within 4 KiB of the candidate.
inline bool FindInversePair(const std::vector<uint8_t>& bytes, uint64_t base_offset, Candidate& candidate)
{
    if (bytes.size() < 128) return false;
    const uint64_t local = candidate.byte_offset - base_offset;
    const uint64_t lo = local > 4096 ? ((local - 4096) & ~uint64_t(15)) : 0;
    const uint64_t hi = std::min<uint64_t>(bytes.size() - 64, local + 4096);
    for (uint64_t offset = lo; offset <= hi; offset += 16) {
        if (offset + 64 > local && offset < local + 64) continue;
        if (IsInversePair(candidate.matrix, LoadMatrix(bytes, static_cast<size_t>(offset), candidate.layout))) {
            candidate.has_inverse_pair = true;
            candidate.inverse_byte_offset = base_offset + offset;
            return true;
        }
    }
    return false;
}

inline void FindInversePairs(const Snapshot& s, Scan& result)
{
    for (auto& candidate : result.candidates)
        if (FindInversePair(s.bytes, s.base_offset, candidate)) ++result.inverse_pairs;
}

// VARIANT: camera/register-grid
// Two matrices never share a register. A ViewProjection without its inverse that reaches into a projection beside it is
// the end of one matrix and the start of the other, not a camera. Nor is the projection itself, also where it turns the
// picture over (Projection, asked before, knows only the upright one).
inline void DropStraddling(const Snapshot& s, Scan& result)
{
    const auto lone = [](const Candidate& c) { return c.kind == Kind::ViewProjection && !c.has_inverse_pair; };
    if (!s.constants || std::none_of(result.candidates.begin(), result.candidates.end(), lone)) return;
    std::vector<uint64_t> projections;
    for (size_t offset = 0; offset + 64 <= s.bytes.size(); offset += kRegister)
        if (ProjectionPattern(LoadMatrix(s.bytes, offset, Layout::RowMajor)) ||
            ProjectionPattern(LoadMatrix(s.bytes, offset, Layout::ColumnMajor))) projections.push_back(s.base_offset + offset);
    result.candidates.erase(std::remove_if(result.candidates.begin(), result.candidates.end(), [&](const Candidate& c) {
        return lone(c) && std::any_of(projections.begin(), projections.end(), [&](uint64_t p) {
            return p < c.byte_offset + 64 && c.byte_offset < p + 64; });
    }), result.candidates.end());
}

inline bool HasPerspectiveDirection(const uint8_t* bytes, Layout layout)
{
    // The projective row must have unit length in its first three entries.
    // Test only those entries before decoding or classifying the whole matrix.
    const size_t first = layout == Layout::RowMajor ? 12 : 3;
    const size_t step = layout == Layout::RowMajor ? 1 : 4;
    double norm = 0;
    for (size_t i = 0; i < 3; ++i) {
        float value;
        std::memcpy(&value, bytes + (first + i * step) * sizeof(value), sizeof(value));
        norm += double(value) * value;
    }
    return Near(norm, 1, 2e-3);
}

// For callers that require a paired VP, retain FindMatrices' ordering,
// exclusion of simple matrices and per-kind overflow rule. Classifying
// inverse-only or rigid-view candidates cannot change this result.
template<class Accept>
inline bool FindPairedViewProjection(const std::vector<uint8_t>& bytes, Candidate& paired, Accept accept)
{
    if (bytes.size() < 128 || bytes.size() % 4 || bytes.size() > 1024 * 1024) return false;
    std::vector<Candidate> candidates;
    for (size_t offset = 0; offset <= bytes.size() - 64; offset += kRegister) {
        const uint8_t* block = bytes.data() + offset;
        const bool row = HasPerspectiveDirection(block, Layout::RowMajor);
        const bool column = HasPerspectiveDirection(block, Layout::ColumnMajor);
        if (!row && !column) continue;

        const Matrix r = LoadMatrix(bytes, offset, Layout::RowMajor);
        const Matrix c = LoadMatrix(bytes, offset, Layout::ColumnMajor);
        Candidate vp_row{}, vp_column{};
        const bool row_vp = row && ViewProjection(r, vp_row);
        const bool column_vp = column && ViewProjection(c, vp_column);
        if (!row_vp && !column_vp) continue;
        Candidate simple{};
        if (Projection(r, simple) || RigidView(r, simple) || Projection(c, simple) || RigidView(c, simple)) continue;

        if (row_vp) {
            vp_row.layout = Layout::RowMajor;
            vp_row.byte_offset = offset;
            candidates.push_back(vp_row);
        }
        if (column_vp) {
            vp_column.layout = Layout::ColumnMajor;
            vp_column.byte_offset = offset;
            candidates.push_back(vp_column);
        }
        if (candidates.size() > 256) return false;
    }
    // camera/lens-is-no-camera: a camera first, wherever it is stored; a lens alone only where there is none.
    for (const bool lens : {false, true})
        for (auto& candidate : candidates) {
            if (LensAlone(candidate.matrix) != lens || !accept(candidate) || !FindInversePair(bytes, 0, candidate)) continue;
            paired = candidate;
            return true;
        }
    return false;
}

inline bool FindPairedViewProjection(const std::vector<uint8_t>& bytes, Candidate& paired) {
    return FindPairedViewProjection(bytes, paired, [](const Candidate&) { return true; });
}
inline Scan FindMatrices(const Snapshot& s,bool allow_partial_hypotheses=false) {
    Scan result{}; result.sync = s.sync;result.partial_capture=!s.complete;
    if (!Known(s.session) || !Known(s.epoch) || !Known(s.submission) || !Known(s.resource) || !Known(s.content_version) ||
        (!s.complete && !allow_partial_hypotheses) || !s.lifetime_valid || s.sync == Sync::Unknown || s.base_offset % 4 ||
        s.bytes.size() % 4 || s.bytes.size() < 64 ||
        s.base_offset > std::numeric_limits<uint64_t>::max()-s.bytes.size()) {
        result.unavailable = true; return result;
    }
    if (s.bytes.size() > 1024*1024) { result.capacity_exceeded = true; return result; }
    std::array<size_t,4> counts{};
    for (size_t offset = 0; offset <= s.bytes.size()-64; offset += s.constants ? kRegister : 4) {
        Matrix row{};
        for (size_t i = 0; i < 16; ++i) {
            float value{}; std::memcpy(&value,s.bytes.data()+offset+i*4,4);
            row[i] = value;
        }
        Matrix transposed{};
        for(size_t r=0;r<4;++r) for(size_t col=0;col<4;++col) transposed[r*4+col]=row[col*4+r];
        Candidate simple{};
        const bool has_simple=Projection(row,simple) || RigidView(row,simple) ||
            Projection(transposed,simple) || RigidView(transposed,simple);
        for (Layout layout : {Layout::RowMajor,Layout::ColumnMajor}) {
            Matrix m{};
            for (size_t r = 0; r < 4; ++r) for (size_t col = 0; col < 4; ++col)
                m[r*4+col] = layout == Layout::RowMajor ? row[r*4+col] : row[col*4+r];
            Candidate c{};
            if (!(Projection(m,c) || RigidView(m,c) ||
                (!has_simple && (ViewProjection(m,c) || InverseViewProjection(m,c))))) continue;
            c.layout = layout;c.byte_offset = s.base_offset+offset;
            auto& count = counts[static_cast<size_t>(c.kind)];
            auto& overflow = c.kind == Kind::Projection ? result.projection_overflow :
                c.kind == Kind::RigidView ? result.rigid_overflow :
                c.kind == Kind::ViewProjection ? result.combined_overflow : result.inverse_overflow;
            if (overflow) continue;
            if (++count > 256) {
                overflow = true; result.capacity_exceeded = true;
                // An overflowing kind has no apparent truncated winner, but must
                // not erase other kinds or stop scanning for later projections.
                result.candidates.erase(std::remove_if(result.candidates.begin(), result.candidates.end(),
                    [&](const Candidate& prior) { return prior.kind == c.kind; }), result.candidates.end());
            } else {
                result.candidates.push_back(c);
            }
        }
    }
    FindInversePairs(s,result); // C12
    DropStraddling(s,result);
    return result;
}

struct OffsetMeasurement { bool available{}; double x{}, y{}; };
// The reference must be an independently established UNJITTERED projection of
// the same camera. Otherwise this is merely off-axis projection, not jitter.
inline OffsetMeasurement MeasureOffset(const Candidate& current, const Candidate& reference,
    uint32_t width, uint32_t height) {
    if (current.kind != Kind::Projection || reference.kind != Kind::Projection || !width || !height)
        return {};
    Candidate a{}, b{};
    if (!Projection(current.matrix,a) || !Projection(reference.matrix,b)) return {};
    for (size_t i = 0; i < 16; ++i)
        if (i != 2 && i != 6 && !Near(current.matrix[i],reference.matrix[i])) return {};
    return {true, (current.matrix[2]-reference.matrix[2])*a.handedness*width*0.5,
        -(current.matrix[6]-reference.matrix[6])*a.handedness*height*0.5};
}
enum class Continuity { Unknown, Continuous, Discontinuity };
inline Continuity CompareViews(const Snapshot& previous_scope, const Candidate& previous,
    const Snapshot& current_scope, const Candidate& current, bool adjacent_frames,
    double max_translation, double max_rotation_radians) {
    if (!adjacent_frames || !previous_scope.complete || !current_scope.complete || !previous_scope.lifetime_valid ||
        !current_scope.lifetime_valid || previous_scope.sync == Sync::Unknown || current_scope.sync == Sync::Unknown ||
        !Known(previous_scope.session) || !Known(previous_scope.epoch) || !Known(previous_scope.resource) ||
        !Known(previous_scope.submission) || !Known(current_scope.submission) ||
        !Known(previous_scope.content_version) || !Known(current_scope.content_version) ||
        previous_scope.session != current_scope.session || previous_scope.epoch != current_scope.epoch ||
        previous_scope.resource != current_scope.resource || current_scope.submission <= previous_scope.submission ||
        previous.byte_offset != current.byte_offset || previous.layout != current.layout ||
        previous.kind != Kind::RigidView || current.kind != Kind::RigidView ||
        !std::isfinite(max_translation) || max_translation <= 0 || !std::isfinite(max_rotation_radians) ||
        max_rotation_radians <= 0 || max_rotation_radians > 3.141592653589793) return Continuity::Unknown;
    Candidate a{}, b{};
    if (!RigidView(previous.matrix,a) || !RigidView(current.matrix,b)) return Continuity::Unknown;
    if (a.handedness != b.handedness) return Continuity::Discontinuity;
    double distance_squared = 0, trace = 0;
    for (size_t i = 0; i < 3; ++i) {
        const double delta = a.position[i]-b.position[i]; distance_squared += delta*delta;
        for (size_t j = 0; j < 3; ++j) trace += a.matrix[i*4+j]*b.matrix[i*4+j];
    }
    const double cosine = (trace-1)*0.5;
    const double angle = std::acos(cosine < -1 ? -1 : (cosine > 1 ? 1 : cosine));
    return std::sqrt(distance_squared) > max_translation || angle > max_rotation_radians ?
        Continuity::Discontinuity : Continuity::Continuous;
}
} // namespace na::camera
