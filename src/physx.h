// physx.h — マップ三角形データ (strinova_mesh.bin) ロード + BVH + レイキャスト
//   dump_mesh.exe が生成するワールド空間三角形データを読み込み、
//   カメラ→敵ボーンの視線判定をCPU側で行う (DMA不使用・高速)
#pragma once
#include "math.h"
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <vector>
#include <algorithm>
#include <cmath>
#include <string>

class MapCollision {
public:
    struct Node {          // 32B compact BVH node
        float bmin[3], bmax[3];
        int32_t left, right;   // internal: child node idx; leaf: left=-1, right=start idx into triIdx
        int32_t start, count;  // leaf only
    };

    bool loaded = false;
    std::string mapName;
    FVector boundsMin{}, boundsMax{};
    uint64_t nTris = 0;

private:
    std::vector<FVector>  verts_;
    std::vector<uint32_t> tris_;       // 3 idx per tri
    std::vector<uint32_t> triOrder_;   // BVH leaf → tri index
    std::vector<Node>     nodes_;

    // ---- BVH build (median split on longest axis of centroids) ----
    int BuildNode(int start, int count, std::vector<FVector>& cents,
                  std::vector<FVector>& tmins, std::vector<FVector>& tmaxs) {
        Node n{}; n.start = start; n.count = count;
        FVector bmin{ 1e30f,1e30f,1e30f }, bmax{ -1e30f,-1e30f,-1e30f };
        for (int i = start; i < start + count; i++) {
            int t = triOrder_[i];
            bmin.x = std::min(bmin.x, tmins[t].x); bmin.y = std::min(bmin.y, tmins[t].y); bmin.z = std::min(bmin.z, tmins[t].z);
            bmax.x = std::max(bmax.x, tmaxs[t].x); bmax.y = std::max(bmax.y, tmaxs[t].y); bmax.z = std::max(bmax.z, tmaxs[t].z);
        }
        n.bmin[0] = bmin.x; n.bmin[1] = bmin.y; n.bmin[2] = bmin.z;
        n.bmax[0] = bmax.x; n.bmax[1] = bmax.y; n.bmax[2] = bmax.z;
        int idx = (int)nodes_.size(); nodes_.push_back(n);
        if (count <= 8) { nodes_[idx].left = -1; return idx; }

        // longest axis of centroid bounds
        FVector cmin{ 1e30f,1e30f,1e30f }, cmax{ -1e30f,-1e30f,-1e30f };
        for (int i = start; i < start + count; i++) {
            auto& c = cents[triOrder_[i]];
            cmin.x = std::min(cmin.x, c.x); cmin.y = std::min(cmin.y, c.y); cmin.z = std::min(cmin.z, c.z);
            cmax.x = std::max(cmax.x, c.x); cmax.y = std::max(cmax.y, c.y); cmax.z = std::max(cmax.z, c.z);
        }
        float ex = cmax.x - cmin.x, ey = cmax.y - cmin.y, ez = cmax.z - cmin.z;
        int ax = (ex > ey && ex > ez) ? 0 : (ey > ez ? 1 : 2);
        auto key = [&](uint32_t t) { return ax == 0 ? cents[t].x : ax == 1 ? cents[t].y : cents[t].z; };
        std::sort(triOrder_.begin() + start, triOrder_.begin() + start + count,
                  [&](uint32_t a, uint32_t b) { return key(a) < key(b); });
        int half = count / 2;
        nodes_[idx].left  = BuildNode(start, half, cents, tmins, tmaxs);
        nodes_[idx].right = BuildNode(start + half, count - half, cents, tmins, tmaxs);
        nodes_[idx].count = 0;
        return idx;
    }

    static inline bool SlabHit(const float* bmin, const float* bmax,
                               const FVector& o, const FVector& invD, float tMax) {
        float t0 = 0.f;
        for (int i = 0; i < 3; i++) {
            float oo = i == 0 ? o.x : i == 1 ? o.y : o.z;
            float id = i == 0 ? invD.x : i == 1 ? invD.y : invD.z;
            float t1 = (bmin[i] - oo) * id, t2 = (bmax[i] - oo) * id;
            if (t1 > t2) std::swap(t1, t2);
            t0 = t1 > t0 ? t1 : t0;
            tMax = t2 < tMax ? t2 : tMax;
            if (tMax < t0) return false;
        }
        return true;
    }

public:
    bool Load(const char* path) {
        FILE* f = fopen(path, "rb");
        if (!f) return false;
        uint32_t magic, nm;
        if (fread(&magic, 4, 1, f) != 1 || magic != 0x534D5348u) { fclose(f); return false; }
        if (fread(&nm, 4, 1, f) != 1 || nm == 0 || nm > 0x10000) { fclose(f); return false; }

        verts_.clear(); tris_.clear();
        uint32_t vo = 0;
        for (uint32_t m = 0; m < nm; m++) {
            uint32_t nv, nt;
            if (fread(&nv, 4, 1, f) != 1 || fread(&nt, 4, 1, f) != 1) { fclose(f); return false; }
            if (nv > 10000000 || nt > 30000000) { fclose(f); return false; }
            size_t vb = verts_.size(), tb = tris_.size();
            verts_.resize(vb + nv); tris_.resize(tb + (size_t)nt * 3);
            if (fread(verts_.data() + vb, 12, nv, f) != nv) { fclose(f); return false; }
            if (fread(tris_.data() + tb, 12, nt, f) != nt) { fclose(f); return false; }
            for (size_t i = tb; i < tris_.size(); i++) tris_[i] += vo;
            vo += nv;
        }
        fclose(f);

        if (verts_.empty() || tris_.empty()) return false;
        nTris = tris_.size() / 3;

        boundsMin = { 1e30f,1e30f,1e30f }; boundsMax = { -1e30f,-1e30f,-1e30f };
        for (auto& v : verts_) {
            boundsMin.x = std::min(boundsMin.x, v.x); boundsMin.y = std::min(boundsMin.y, v.y); boundsMin.z = std::min(boundsMin.z, v.z);
            boundsMax.x = std::max(boundsMax.x, v.x); boundsMax.y = std::max(boundsMax.y, v.y); boundsMax.z = std::max(boundsMax.z, v.z);
        }

        // per-tri data
        uint32_t nt3 = (uint32_t)nTris;
        std::vector<FVector> cents(nt3), tmins(nt3), tmaxs(nt3);
        triOrder_.resize(nt3);
        for (uint32_t i = 0; i < nt3; i++) {
            auto& a = verts_[tris_[i*3]], &b = verts_[tris_[i*3+1]], &c = verts_[tris_[i*3+2]];
            cents[i] = { (a.x+b.x+c.x)/3.f, (a.y+b.y+c.y)/3.f, (a.z+b.z+c.z)/3.f };
            tmins[i] = { std::min({a.x,b.x,c.x}), std::min({a.y,b.y,c.y}), std::min({a.z,b.z,c.z}) };
            tmaxs[i] = { std::max({a.x,b.x,c.x}), std::max({a.y,b.y,c.y}), std::max({a.z,b.z,c.z}) };
            triOrder_[i] = i;
        }
        nodes_.reserve(nt3 / 4);
        BuildNode(0, nt3, cents, tmins, tmaxs);
        loaded = true;
        return true;
    }

    // レイ o→d (正規化) を発射。遮る三角形があればその距離を返す (なければ-1)
    float RaycastHit(const FVector& o, const FVector& d, float maxT) const {
        if (!loaded || nodes_.empty()) return -1.f;
        FVector invD{ 1.f / (fabsf(d.x) < 1e-8f ? 1e-8f : d.x),
                      1.f / (fabsf(d.y) < 1e-8f ? 1e-8f : d.y),
                      1.f / (fabsf(d.z) < 1e-8f ? 1e-8f : d.z) };
        int stack[64]; int sp = 0;
        stack[sp++] = 0;
        float best = maxT;
        while (sp) {
            int ni = stack[--sp];
            auto& n = nodes_[ni];
            if (!SlabHit(n.bmin, n.bmax, o, invD, best)) continue;
            if (n.left < 0) {
                for (int i = n.start; i < n.start + n.count; i++) {
                    uint32_t t = triOrder_[i] * 3;
                    auto& a = verts_[tris_[t]], &b = verts_[tris_[t+1]], &c = verts_[tris_[t+2]];
                    // Möller–Trumbore
                    FVector e1{ b.x-a.x, b.y-a.y, b.z-a.z };
                    FVector e2{ c.x-a.x, c.y-a.y, c.z-a.z };
                    FVector p = Cross(d, e2);
                    float det = e1.Dot(p);
                    if (fabsf(det) < 1e-7f) continue;
                    float inv = 1.f / det;
                    FVector s{ o.x-a.x, o.y-a.y, o.z-a.z };
                    float u = s.Dot(p) * inv;
                    if (u < 0.f || u > 1.f) continue;
                    FVector q = Cross(s, e1);
                    float v = d.Dot(q) * inv;
                    if (v < 0.f || u + v > 1.f) continue;
                    float tt = e2.Dot(q) * inv;
                    if (tt > 1.f && tt < best) best = tt;   // >1cm先のみ (自己衝突回避)
                }
            } else {
                if (sp < 62) { stack[sp++] = n.left; stack[sp++] = n.right; }
            }
        }
        return best < maxT ? best : -1.f;
    }

    // 点A→点B の視線判定: 遮られてたらfalse
    bool HasLineOfSight(const FVector& a, const FVector& b) const {
        FVector d{ b.x - a.x, b.y - a.y, b.z - a.z };
        float dist = sqrtf(d.x*d.x + d.y*d.y + d.z*d.z);
        if (dist < 1.f) return true;
        d.x /= dist; d.y /= dist; d.z /= dist;
        float hit = RaycastHit(a, d, dist - 1.f);
        return hit < 0.f;
    }

    // 自身がバウンズ内にいるか (stale検知用)
    bool ContainsXZ(const FVector& p, float margin) const {
        return loaded
            && p.x > boundsMin.x - margin && p.x < boundsMax.x + margin
            && p.y > boundsMin.y - margin && p.y < boundsMax.y + margin;
    }
};

inline MapCollision g_map;
