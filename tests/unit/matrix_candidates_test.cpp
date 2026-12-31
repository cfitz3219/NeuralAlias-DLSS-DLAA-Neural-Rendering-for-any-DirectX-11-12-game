#include "test_support.hpp"
#include "providers/camera/matrix_candidates.hpp"
using namespace na::camera;
static Matrix perspective(bool reverse=false, double sign=1) {
    const double n=0.1,f=30;
    return {1.3,0,0,0, 0,1.8,0,0, 0,0,
        sign*(reverse ? n/(n-f) : f/(f-n)), reverse ? n*f/(f-n) : -n*f/(f-n),
        0,0,sign,0};
}
static Matrix view(double x=0) { return {1,0,0,-x, 0,1,0,0, 0,0,1,0, 0,0,0,1}; }
static Snapshot snapshot(const Matrix& m, bool transpose=false) {
    Snapshot s{1,2,3,4,5,16,Sync::AppSyncUnknown,true,true,{}};
    s.bytes.resize(64);
    for (size_t r=0;r<4;++r) for (size_t c=0;c<4;++c) {
        const float v=static_cast<float>(m[transpose ? c*4+r : r*4+c]);
        std::memcpy(s.bytes.data()+(r*4+c)*4,&v,4);
    }
    return s;
}
static Snapshot Block(std::initializer_list<Matrix> matrices, bool column) { // a shader's constant block, from its start
    Snapshot s = snapshot(*matrices.begin(), column);
    s.bytes.clear();
    for (const auto& m : matrices) { const auto one = snapshot(m, column).bytes; s.bytes.insert(s.bytes.end(), one.begin(), one.end()); }
    s.constants = true;
    return s;
}
static Matrix Times(const Matrix& p, const Matrix& v) {
    Matrix vp{};
    for (size_t r = 0; r < 4; ++r) for (size_t c = 0; c < 4; ++c) for (size_t k = 0; k < 4; ++k) vp[r*4+c] += p[r*4+k]*v[k*4+c];
    return vp;
}
static Matrix Inverse(const Matrix& m) { Matrix i{}; CHECK(Invert(m, i)); return i; }
// Sniper Elite Resistance's lens (its block, captured Dec 29 and 30 2026): upside down, reversed, near 0.1.
static const Matrix kLens{0.8977,0,0,0, 0,-2.1445,0,0, 0,0,-5e-5,0.1, 0,0,1,0};
static const Matrix kView{0.8,0,0.6,-12, 0,1,0,3, -0.6,0,0.8,-20, 0,0,0,1};
int main() { return test::run({
    {"a game that shows only its lens keeps it", [] {
        for (bool column : {false,true}) {
            const auto block = Block({kLens, Inverse(kLens)}, column);
            Candidate c{};
            CHECK(FindPairedViewProjection(block.bytes, c));
            CHECK(c.byte_offset == 0 && LensAlone(c.matrix)); // the place it was read from before
        }
        LensStandIn rule;
        const LensStandIn::Place at{1, 768, 64};
        unsigned looks = 0;
        for (uint64_t frame = 1; frame <= 6000; ++frame) {
            CHECK(rule.IsLens(kLens, at) && rule.MayStandIn(frame)); // never refused
            rule.TookLens();
            looks += rule.Look(frame);
        }
        CHECK(looks >= 40 && looks <= 60); // and the search for a better one stays rare
    }},
    {"the camera is taken before the lens stored in front of it", [] {
        const auto real = Times(kLens, kView);
        CHECK(!LensAlone(real));
        for (bool column : {false,true}) {
            // Sniper's block: view, lens, camera, inverse view, inverse lens, inverse camera.
            const auto block = Block({kView, kLens, real, Inverse(kView), Inverse(kLens), Inverse(real)}, column);
            Candidate c{};
            CHECK(FindPairedViewProjection(block.bytes, c));
            CHECK(c.byte_offset == 128 && c.inverse_byte_offset == 320);
            for (const auto& f : FindMatrices(block).candidates) // DX12: all else that is listed with its inverse is the lens
                if (f.kind == Kind::ViewProjection && f.has_inverse_pair) CHECK(LensAlone(f.matrix) == (f.byte_offset - block.base_offset != 128));
        }
    }},
    {"the camera's own place is believed when it comes to rest on the axes", [] {
        LensStandIn rule;
        const LensStandIn::Place camera{2, 768, 128}, lens{2, 768, 64};
        rule.TookReal(100, camera);
        CHECK(!rule.IsLens(kLens, camera) && rule.IsLens(kLens, lens));
        CHECK(!rule.MayStandIn(101) && !rule.MayStandIn(104)); // a short gap is bridged by the camera's movement
        CHECK(rule.MayStandIn(105)); // a longer one is not left without a picture
        rule.TookLens();
        CHECK(rule.Look(105) && rule.Look(105) && !rule.Look(106) && rule.Look(109));
        rule.TookReal(110, camera);
        CHECK(!rule.Standing());
    }},
    {"a search reaches every block, however many one place fills", [] {
        SearchReach reach;
        const auto address = [](size_t i) { return SearchReach::Address{i, 256}; };
        CHECK(reach.Beyond(256, 256, 1, address).empty() && reach.Ranked(256, 256, 1) == 256); // all are read already
        std::vector<int> seen(508);
        for (uint64_t frame = 2; frame <= 18; ++frame) {
            const size_t ranked = reach.Ranked(508, 256, frame);
            const auto beyond = reach.Beyond(508, 256, frame, address);
            CHECK(ranked + beyond.size() <= 256); // never more than before
            CHECK(ranked == (frame % 2 ? 256 - SearchReach::kTurn : 256)); // and the same ones on every second picture
            for (size_t i : beyond) { CHECK(i >= 256 && i < 508); ++seen[i]; }
            reach.Missed();
        }
        for (size_t i = 256; i < 508; ++i) CHECK(seen[i] >= 1);
        // Block 360 of 508 held the camera on Dec 30: from then on it is read whenever the others hold none.
        reach.Carried(address(359));
        reach.Found();
        for (uint64_t frame = 19; frame <= 40; ++frame) {
            const auto beyond = reach.Beyond(508, 256, frame, address);
            CHECK(beyond.size() == 1 && beyond.front() == 359 && reach.Ranked(508, 256, frame) == 256);
        }
        for (size_t i = 0; i < 8; ++i) reach.Carried(address(i));
        CHECK(!reach.Recent(address(359)) && reach.Recent(address(0)));
    }},
    {"combined and inverse perspective views survive rotation translation and transpose", [] {
        for(bool reverse:{false,true}) for(bool column:{false,true}) {
            Matrix v{0.8,0,0.6,-12,0,1,0,3,-0.6,0,0.8,-20,0,0,0,1};
            const auto p=perspective(reverse);Matrix vp{};
            for(size_t r=0;r<4;++r) for(size_t c=0;c<4;++c) for(size_t k=0;k<4;++k) vp[r*4+c]+=p[r*4+k]*v[k*4+c];
            for(bool inverted:{false,true}) {
                Matrix m=vp;if(inverted) CHECK(Invert(vp,m));
                auto s=snapshot(m,column);s.complete=false;
                CHECK(FindMatrices(s).unavailable);
                const auto scan=FindMatrices(s,true);CHECK(!scan.unavailable && scan.partial_capture);
                bool found=false;for(const auto& c:scan.candidates) if(c.kind==(inverted?Kind::InverseViewProjection:Kind::ViewProjection) &&
                    c.layout==(column?Layout::ColumnMajor:Layout::RowMajor)) {found=true;NEAR(c.near_plane,0.1,0.0001);}
                CHECK(found);
            }
        }
        Candidate c{};Matrix shear{1,2,3,4,5,6,7,8,9,10,11,12,0,0,1,0};
        CHECK(!ViewProjection(shear,c) && !InverseViewProjection(shear,c));
    }},
    {"projection conventions and layouts recover near far", [] {
        for (bool reverse : {false,true}) for (double sign : {-1.0,1.0}) for (bool column : {false,true}) {
            const auto r=FindMatrices(snapshot(perspective(reverse,sign),column));
            CHECK(!r.unavailable && !r.capacity_exceeded && r.candidates.size()==1);
            const auto& c=r.candidates[0];
            CHECK(c.kind==Kind::Projection && c.reversed==reverse && c.handedness==sign);
            CHECK(c.layout==(column ? Layout::ColumnMajor : Layout::RowMajor));
            NEAR(c.near_plane,0.1,1e-6); NEAR(c.far_plane,30,0.001);
            CHECK(r.sync==Sync::AppSyncUnknown); // no synchronization upgrade
        }
    }},
    {"infinite far supported but orthographic and invalid projection rejected", [] {
        auto m=perspective(); m[10]=1; m[11]=-0.1;
        Candidate c{}; CHECK(Projection(m,c) && std::isinf(c.far_plane));
        CHECK(!Projection(view(),c)); m[11]=0; CHECK(!Projection(m,c));
        m=perspective(); m[0]=std::nan(""); CHECK(!Projection(m,c));
    }},
    {"rigid view recovers position but object transforms stay hypotheses", [] {
        Candidate c{}; CHECK(RigidView(view(2),c)); NEAR(c.position[0],2,1e-9);
        auto m=view(); m[0]=2; CHECK(!RigidView(m,c));
        m=view(); m[0]=-1; CHECK(RigidView(m,c) && c.handedness==-1);
        CHECK(FindMatrices(snapshot(view())).candidates.size()==2); // symmetric layout ambiguity
    }},
    {"snapshot losses unknown sync alignment and overflow fail visibly", [] {
        auto s=snapshot(perspective()); s.complete=false; CHECK(FindMatrices(s).unavailable);
        s=snapshot(perspective()); s.sync=Sync::Unknown; CHECK(FindMatrices(s).unavailable);
        s=snapshot(perspective()); s.base_offset=2; CHECK(FindMatrices(s).unavailable);
        s=snapshot(perspective()); s.base_offset=UINT64_MAX-3; CHECK(FindMatrices(s).unavailable);
        s=snapshot(perspective()); s.bytes.pop_back(); CHECK(FindMatrices(s).unavailable);
        s=snapshot(perspective()); s.content_version=UINT64_MAX; CHECK(FindMatrices(s).unavailable);
        s=snapshot(perspective()); s.bytes.resize(1024*1024+4); CHECK(FindMatrices(s).capacity_exceeded);
    }},
    {"candidate flood never returns a truncated apparent winner", [] {
        auto s=snapshot(view()); const auto bytes=s.bytes;
        for (unsigned i=0;i<300;++i) s.bytes.insert(s.bytes.end(),bytes.begin(),bytes.end());
        const auto r=FindMatrices(s); CHECK(r.capacity_exceeded && r.candidates.empty());
    }},
    {"rigid overflow preserves projections before and after flood", [] {
        for (bool first : {false,true}) {
            auto s=snapshot(view()); const auto bytes=s.bytes;
            for (unsigned i=0;i<300;++i) s.bytes.insert(s.bytes.end(),bytes.begin(),bytes.end());
            const auto p=snapshot(perspective());
            if (first) s.bytes.insert(s.bytes.begin(),p.bytes.begin(),p.bytes.end());
            else s.bytes.insert(s.bytes.end(),p.bytes.begin(),p.bytes.end());
            const auto r=FindMatrices(s);
            CHECK(r.capacity_exceeded && r.rigid_overflow && !r.projection_overflow);
            CHECK(r.candidates.size()==1 && r.candidates[0].kind==Kind::Projection);
        }
    }},
    {"handedness changes cannot appear continuous", [] {
        auto prior=snapshot(view()), next=prior; ++next.submission; ++next.content_version;
        auto reflected=view(); reflected[10]=-1;
        Candidate a{},b{}; CHECK(RigidView(view(),a)); CHECK(RigidView(reflected,b));
        CHECK(CompareViews(prior,a,next,b,true,1,3)==Continuity::Discontinuity);
        CHECK(CompareViews(prior,b,next,b,true,1,3)==Continuity::Continuous);
    }},
    {"jitter measurement requires matching independent reference", [] {
        Candidate reference{},current{}; CHECK(Projection(perspective(),reference));
        auto m=perspective(); m[2]=2*0.25/1920; m[6]=-2*(-0.375)/1080;
        CHECK(Projection(m,current)); const auto offset=MeasureOffset(current,reference,1920,1080);
        CHECK(offset.available); NEAR(offset.x,0.25,1e-9); NEAR(offset.y,-0.375,1e-9);
        current.matrix[0]*=2; CHECK(!MeasureOffset(current,reference,1920,1080).available);
    }},
    {"continuity detects jumps and rejects missing lineage", [] {
        auto prior=snapshot(view()), next=snapshot(view(0.12)); ++next.submission; ++next.content_version;
        Candidate a{},b{}; CHECK(RigidView(view(),a)); CHECK(RigidView(view(0.12),b));
        CHECK(CompareViews(prior,a,next,b,true,0.5,0.5)==Continuity::Continuous);
        CHECK(RigidView(view(2),b));
        CHECK(CompareViews(prior,a,next,b,true,0.5,0.5)==Continuity::Discontinuity);
        CHECK(CompareViews(prior,a,next,b,false,0.5,0.5)==Continuity::Unknown);
        ++next.epoch; CHECK(CompareViews(prior,a,next,b,true,0.5,0.5)==Continuity::Unknown);
    }},
    {"paired-only scan chooses the same camera as the full scan", [] {
        const Matrix v{0.8,0,0.6,-12,0,1,0,3,-0.6,0,0.8,-20,0,0,0,1};
        auto compare = [](const Snapshot& s) {
            const auto full = FindMatrices(s);
            const auto expected = std::find_if(full.candidates.begin(), full.candidates.end(), [](const Candidate& c) {
                return c.kind == Kind::ViewProjection && c.has_inverse_pair;
            });
            Candidate got{};
            const bool found = FindPairedViewProjection(s.bytes, got);
            CHECK(found == (expected != full.candidates.end()));
            if (found && expected != full.candidates.end()) {
                CHECK(got.byte_offset + s.base_offset == expected->byte_offset);
                CHECK(got.inverse_byte_offset + s.base_offset == expected->inverse_byte_offset);
                CHECK(got.layout == expected->layout && got.matrix == expected->matrix && got.reversed == expected->reversed);
            }
            return found;
        };
        for (bool reverse : {false,true}) for (bool column : {false,true}) {
            const auto projection = perspective(reverse);
            Matrix vp{};
            for (size_t r = 0; r < 4; ++r) for (size_t c = 0; c < 4; ++c) for (size_t k = 0; k < 4; ++k)
                vp[r*4+c] += projection[r*4+k] * v[k*4+c];
            Matrix inverse{};
            CHECK(Invert(vp, inverse));
            auto s = snapshot(v, column);
            const auto matrix = snapshot(vp, column).bytes;
            const auto inverse_bytes = snapshot(inverse, column).bytes;
            s.bytes.insert(s.bytes.end(), inverse_bytes.begin(), inverse_bytes.end());
            s.bytes.insert(s.bytes.end(), matrix.begin(), matrix.end());
            CHECK(compare(s)); // inverse before VP and a rigid block at the head
            for (unsigned i = 0; i < 260; ++i)
                s.bytes.insert(s.bytes.end(), matrix.begin(), matrix.end());
            CHECK(!compare(s)); // retain the full scan's combined-candidate overflow behavior
        }
        auto s = snapshot(view());
        s.bytes.resize(512);
        for (unsigned i = 0; i < 32; ++i) {
            for (size_t j = 0; j < s.bytes.size(); ++j) s.bytes[j] = uint8_t(j * 37 + i * 13);
            CHECK(!compare(s));
        }
    }},
    {"C12: a view-projection stored with its inverse is marked as an inverse pair", [] {
        Matrix v{0.8,0,0.6,-12,0,1,0,3,-0.6,0,0.8,-20,0,0,0,1};
        const auto p=perspective(true);Matrix vp{};
        for(size_t r=0;r<4;++r) for(size_t c=0;c<4;++c) for(size_t k=0;k<4;++k) vp[r*4+c]+=p[r*4+k]*v[k*4+c];
        Matrix inv{};CHECK(Invert(vp,inv));
        CHECK(IsInversePair(vp,inv) && !IsInversePair(vp,vp));
        for(bool column:{false,true}) {
            // [VP][InvVP] packed like a per-view constant buffer (16-byte registers).
            auto s=snapshot(vp,column);const auto si=snapshot(inv,column);
            s.bytes.insert(s.bytes.end(),si.bytes.begin(),si.bytes.end());
            const auto scan=FindMatrices(s);
            bool paired=false;
            for(const auto& c:scan.candidates)
                if(c.kind==Kind::ViewProjection && c.layout==(column?Layout::ColumnMajor:Layout::RowMajor) && c.byte_offset==16)
                    paired=c.has_inverse_pair && c.inverse_byte_offset==16+64;
            CHECK(paired && scan.inverse_pairs>=1);
        }
        // Alone, or next to an unrelated matrix, a view-projection has no pair.
        auto lone=snapshot(vp);const Matrix other{2,0,0,1,0,3,0,2,0,0,4,3,0,0,0,1};const auto so=snapshot(other);
        lone.bytes.insert(lone.bytes.end(),so.bytes.begin(),so.bytes.end());
        const auto none=FindMatrices(lone);
        bool any=false;for(const auto& c:none.candidates) if(c.kind==Kind::ViewProjection && c.byte_offset==16) any=c.has_inverse_pair;
        CHECK(!any);
    }},
    {"the seam between a view and the projection after it is never the camera (c72db111)", [] {
        // The rule for games that upload no inverse took the end of one matrix and the start of the next for a camera
        // that never moves, before the real one behind them. The block: view, projection and their product.
        for (bool reverse : {false,true}) for (double sign : {-1.0,1.0}) for (bool column : {false,true}) {
            const Matrix v{0.8,0,0.6,-12,0,1,0,3,-0.6,0,0.8,-20,0,0,0,1};
            const auto p = perspective(reverse, sign);
            Matrix vp{};
            for (size_t r = 0; r < 4; ++r) for (size_t c = 0; c < 4; ++c) for (size_t k = 0; k < 4; ++k) vp[r*4+c] += p[r*4+k]*v[k*4+c];
            const auto packed = Block({v, p, vp}, column);
            const auto scan = FindMatrices(packed);
            bool real = false;
            for (const auto& c : scan.candidates) if (c.kind == Kind::ViewProjection) {
                CHECK(c.byte_offset == packed.base_offset + 128); // the product, and nothing that straddles
                real = true;
            }
            CHECK(real);
        }
    }}
}); }
