// Smooth edges for shapes RmlUi cuts from triangles (rounded panels, pills, switch tracks).
// RmlUi's meshes have hard edges and rely on the renderer's multisampling; the game's back buffer
// has none, so curved edges showed stair-steps (Cort, 2026-12-01). This adds a one-pixel skirt
// around a mesh's outline whose outer vertices are fully transparent, so coverage fades across
// the last pixel. Only meshes with a slanted or curved outline get one: text and plain upright
// rectangles are left exactly as they are.
#pragma once

#include <cmath>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace na::glass {

// V needs: position.x/.y (float) and colour members red/green/blue/alpha (bytes, premultiplied).
// `pixel` is the size of one screen pixel in the mesh's units. Returns true when a skirt was added.
template <typename V>
bool AddSmoothEdge(std::vector<V>& vertices, std::vector<int>& indices, float pixel)
{
    const size_t triangles = indices.size() / 3;
    if (triangles == 0 || triangles > 4096 || vertices.size() > 16384) return false;
    // Vertices at the same place count as one point, so the seam between a border and its
    // background (same place, separate vertices) is not mistaken for an outline.
    std::unordered_map<uint64_t, int> point_of;
    std::vector<int> point(vertices.size());
    for (size_t i = 0; i < vertices.size(); ++i) {
        const int64_t qx = static_cast<int64_t>(std::lround(vertices[i].position.x * 16.0f));
        const int64_t qy = static_cast<int64_t>(std::lround(vertices[i].position.y * 16.0f));
        const uint64_t key = (static_cast<uint64_t>(qx & 0xFFFFFFFF) << 32) | static_cast<uint64_t>(qy & 0xFFFFFFFF);
        const auto it = point_of.find(key);
        if (it == point_of.end()) { const int id = static_cast<int>(point_of.size()); point_of.emplace(key, id); point[i] = id; }
        else point[i] = it->second;
    }
    struct Edge { int a, b, opposite, uses; }; // vertex indices of the first triangle that has it
    std::unordered_map<uint64_t, Edge> edges;
    edges.reserve(indices.size());
    for (size_t t = 0; t < triangles; ++t) {
        const int v[3] = {indices[t * 3], indices[t * 3 + 1], indices[t * 3 + 2]};
        for (int e = 0; e < 3; ++e) {
            const int a = v[e], b = v[(e + 1) % 3], c = v[(e + 2) % 3];
            if (a < 0 || b < 0 || c < 0 || static_cast<size_t>(a) >= vertices.size() || static_cast<size_t>(b) >= vertices.size() ||
                static_cast<size_t>(c) >= vertices.size()) return false;
            const int pa = point[static_cast<size_t>(a)], pb = point[static_cast<size_t>(b)];
            if (pa == pb) continue; // a sliver with no length
            const uint64_t key = pa < pb ? (static_cast<uint64_t>(pa) << 32) | static_cast<uint32_t>(pb) : (static_cast<uint64_t>(pb) << 32) | static_cast<uint32_t>(pa);
            auto it = edges.find(key);
            if (it == edges.end()) edges.emplace(key, Edge{a, b, c, 1});
            else ++it->second.uses;
        }
    }
    // The outline: edges only one triangle has. Sum each outline point's outward directions.
    struct Normal { float x = 0, y = 0; int n = 0; };
    std::vector<Normal> normals(point_of.size());
    std::vector<Edge> outline;
    bool slanted = false;
    for (const auto& entry : edges) {
        const Edge& e = entry.second;
        if (e.uses != 1) continue;
        const auto& pa = vertices[static_cast<size_t>(e.a)].position;
        const auto& pb = vertices[static_cast<size_t>(e.b)].position;
        const auto& pc = vertices[static_cast<size_t>(e.opposite)].position;
        const float dx = pb.x - pa.x, dy = pb.y - pa.y;
        const float length = std::sqrt(dx * dx + dy * dy);
        if (length < 1e-4f) continue;
        float nx = dy / length, ny = -dx / length;
        if (nx * (pc.x - pa.x) + ny * (pc.y - pa.y) > 0) { nx = -nx; ny = -ny; } // away from the triangle
        if (std::fabs(dx) > 0.05f && std::fabs(dy) > 0.05f) slanted = true;
        for (const int vi : {e.a, e.b}) {
            Normal& n = normals[static_cast<size_t>(point[static_cast<size_t>(vi)])];
            n.x += nx; n.y += ny; ++n.n;
        }
        outline.push_back(e);
    }
    if (!slanted || outline.empty()) return false;
    // One transparent vertex outside each outline vertex, and two triangles per outline edge.
    std::unordered_map<int, int> outer_of;
    const auto outer = [&](int vi) {
        const auto it = outer_of.find(vi);
        if (it != outer_of.end()) return it->second;
        const Normal& n = normals[static_cast<size_t>(point[static_cast<size_t>(vi)])];
        float nx = n.x, ny = n.y;
        const float length = std::sqrt(nx * nx + ny * ny);
        float reach = pixel;
        if (length > 1e-4f) {
            nx /= length; ny /= length;
            // At a corner the summed direction is shorter than the count: push out further so the
            // skirt stays one pixel wide along both edges (capped for very sharp corners).
            const float spread = length / static_cast<float>(n.n > 0 ? n.n : 1);
            reach = pixel / (spread > 0.5f ? spread : 0.5f);
        } else { nx = ny = 0; }
        V v = vertices[static_cast<size_t>(vi)];
        v.position.x += nx * reach;
        v.position.y += ny * reach;
        v.colour.red = v.colour.green = v.colour.blue = v.colour.alpha = 0;
        const int id = static_cast<int>(vertices.size());
        vertices.push_back(v);
        outer_of.emplace(vi, id);
        return id;
    };
    for (const Edge& e : outline) {
        const int oa = outer(e.a), ob = outer(e.b);
        indices.insert(indices.end(), {e.a, e.b, ob, e.a, ob, oa});
    }
    return true;
}

} // namespace na::glass
