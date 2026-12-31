// probe_geo.cpp - offline check of <map>_geo.bin: bbox, biggest triangles, ray test
// build: cl /O2 /EHsc probe_geo.cpp
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <vector>
#include <algorithm>
#include <cstring>
#include <cstdint>

struct GeoBvhNode { float mn[3], mx[3]; int left, right; int first, count; };
struct GeoRef { float c[3]; int tri; };
static std::vector<float> g_geoTris;
static std::vector<GeoBvhNode> g_geoBvh;
static std::vector<int> g_geoLeafTris;

static inline bool GeoSlab(const float mn[3], const float mx[3], const float o[3], const float d[3],
                           float maxT, float& tEnter) {
    float tmin = 0.0f, tmax = maxT;
    for (int k = 0; k < 3; k++) {
        if (fabsf(d[k]) < 1e-7f) {
            if (o[k] < mn[k] - 1e-4f || o[k] > mx[k] + 1e-4f) return false;
            continue;
        }
        float inv = 1.0f / d[k];
        float t1 = (mn[k] - o[k]) * inv, t2 = (mx[k] - o[k]) * inv;
        if (t1 > t2) { float t = t1; t1 = t2; t2 = t; }
        tmin = fmaxf(tmin, t1);
        tmax = fminf(tmax, t2);
        if (tmin > tmax) return false;
    }
    tEnter = tmin;
    return true;
}

static float GeoTriHitInfo(const float o[3], const float d[3], float maxT, int tri, float outN[3], float* outU, float* outV) {
    const float* p = g_geoTris.data() + (size_t)tri * 9;
    float e1[3] = { p[3] - p[0], p[4] - p[1], p[5] - p[2] };
    float e2[3] = { p[6] - p[0], p[7] - p[1], p[8] - p[2] };
    float h[3] = { d[1] * e2[2] - d[2] * e2[1], d[2] * e2[0] - d[0] * e2[2], d[0] * e2[1] - d[1] * e2[0] };
    if (outN) {
        outN[0] = e1[1] * e2[2] - e1[2] * e2[1];
        outN[1] = e1[2] * e2[0] - e1[0] * e2[2];
        outN[2] = e1[0] * e2[1] - e1[1] * e2[0];
    }
    float a = e1[0] * h[0] + e1[1] * h[1] + e1[2] * h[2];
    if (fabsf(a) < 1e-9f) return -1.0f;
    float f = 1.0f / a;
    float s[3] = { o[0] - p[0], o[1] - p[1], o[2] - p[2] };
    float u = f * (s[0] * h[0] + s[1] * h[1] + s[2] * h[2]);
    if (u < -1e-5f || u > 1.0f + 1e-5f) return -1.0f;
    float q[3] = { s[1] * e1[2] - s[2] * e1[1], s[2] * e1[0] - s[0] * e1[2], s[0] * e1[1] - s[1] * e1[0] };
    float v = f * (d[0] * q[0] + d[1] * q[1] + d[2] * q[2]);
    if (v < -1e-5f || u + v > 1.0f + 1e-5f) return -1.0f;
    float t = f * (e2[0] * q[0] + e2[1] * q[1] + e2[2] * q[2]);
    if (outU) *outU = u; if (outV) *outV = v;
    return (t > 0.001f && t < maxT) ? t : -1.0f;
}

static int GeoBuildBvh(std::vector<GeoRef>& refs, int first, int count, int depth) {
    int idx = (int)g_geoBvh.size();
    g_geoBvh.push_back({});
    GeoBvhNode& n = g_geoBvh[idx];
    for (int k = 0; k < 3; k++) { n.mn[k] = 1e30f; n.mx[k] = -1e30f; }
    for (int i = first; i < first + count; i++) {
        const float* p = g_geoTris.data() + (size_t)refs[i].tri * 9;
        for (int v = 0; v < 9; v++) {
            float val = p[v]; int k = v % 3;
            if (val < n.mn[k]) n.mn[k] = val;
            if (val > n.mx[k]) n.mx[k] = val;
        }
    }
    n.left = n.right = -1; n.first = first; n.count = count;
    if (count <= 4 || depth > 40) return idx;
    int axis = 0;
    if ((n.mx[1] - n.mn[1]) > (n.mx[0] - n.mn[0])) axis = 1;
    if ((n.mx[2] - n.mn[2]) > (n.mx[axis] - n.mn[axis])) axis = 2;
    int mid = count / 2;
    std::nth_element(refs.begin() + first, refs.begin() + first + mid, refs.begin() + first + count,
                     [axis](const GeoRef& a, const GeoRef& b) { return a.c[axis] < b.c[axis]; });
    int l = GeoBuildBvh(refs, first, mid, depth + 1);
    int r = GeoBuildBvh(refs, first + mid, count - mid, depth + 1);
    g_geoBvh[idx].left = l; g_geoBvh[idx].right = r;
    return idx;
}

struct Hit { float t; int tri; float nx, ny, nz; };

static bool GeoRayHitT(const float a[3], const float b[3], Hit* h) {
    float d[3] = { b[0] - a[0], b[1] - a[1], b[2] - a[2] };
    float len2 = d[0]*d[0] + d[1]*d[1] + d[2]*d[2];
    if (len2 < 1e-6f) return false;
    float len = sqrtf(len2), inv = 1.0f / len;
    float dir[3] = { d[0]*inv, d[1]*inv, d[2]*inv };
    float maxT = len - 2.0f; if (maxT < 1.0f) maxT = len;
    float best = -1.0f; float bn[3] = {0,0,0}; int btri = -1;
    int stack[128]; int sp = 0; stack[sp++] = 0;
    while (sp > 0) {
        int idx = stack[--sp];
        const GeoBvhNode& n = g_geoBvh[idx];
        float lim = best > 0.0f ? best : maxT;
        float te;
        if (!GeoSlab(n.mn, n.mx, a, dir, lim, te)) continue;
        if (n.left < 0) {
            for (int i = n.first; i < n.first + n.count; i++) {
                float nrm[3];
                float t = GeoTriHitInfo(a, dir, best > 0.0f ? best : maxT, g_geoLeafTris[i], nrm, NULL, NULL);
                if (t <= 0.0f) continue;
                best = t; bn[0] = nrm[0]; bn[1] = nrm[1]; bn[2] = nrm[2]; btri = g_geoLeafTris[i];
            }
        } else {
            if (sp + 2 > 128) break;
            stack[sp++] = n.left; stack[sp++] = n.right;
        }
    }
    if (best > 0.0f && h) {
        h->t = best; h->tri = btri;
        float nl = sqrtf(bn[0]*bn[0] + bn[1]*bn[1] + bn[2]*bn[2]);
        if (nl < 1e-12f) nl = 1.0f;
        h->nx = bn[0]/nl; h->ny = bn[1]/nl; h->nz = bn[2]/nl;
    }
    return best > 0.0f;
}

int main(int argc, char** argv) {
    if (argc < 2) { printf("usage: probe_geo <geo.bin> [ray a.x a.y a.z b.x b.y b.z ...]\n"); return 1; }
    FILE* f = fopen(argv[1], "rb");
    if (!f) { printf("open fail\n"); return 1; }
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    long nTris = sz / 36;
    printf("file %ld bytes, %ld tris\n", sz, nTris);
    g_geoTris.resize((size_t)sz / 4);
    if (fread(g_geoTris.data(), 1, sz, f) != (size_t)sz) { printf("read fail\n"); return 1; }
    fclose(f);

    // overall bbox + biggest triangles
    float mn[3] = {1e30f,1e30f,1e30f}, mx[3] = {-1e30f,-1e30f,-1e30f};
    struct Big { float area; int tri; };
    std::vector<Big> bigs;
    for (long i = 0; i < nTris; i++) {
        const float* p = g_geoTris.data() + (size_t)i * 9;
        for (int v = 0; v < 9; v++) {
            int k = v % 3;
            if (p[v] < mn[k]) mn[k] = p[v];
            if (p[v] > mx[k]) mx[k] = p[v];
        }
        float e1[3] = { p[3]-p[0], p[4]-p[1], p[5]-p[2] };
        float e2[3] = { p[6]-p[0], p[7]-p[1], p[8]-p[2] };
        float cx = e1[1]*e2[2]-e1[2]*e2[1], cy = e1[2]*e2[0]-e1[0]*e2[2], cz = e1[0]*e2[1]-e1[1]*e2[0];
        float area = 0.5f * sqrtf(cx*cx+cy*cy+cz*cz);
        if (area > 20000.0f) bigs.push_back({area, (int)i});
    }
    printf("bbox min=(%.1f %.1f %.1f) max=(%.1f %.1f %.1f)\n", mn[0],mn[1],mn[2],mx[0],mx[1],mx[2]);
    printf("triangles with area>20000: %zu\n", bigs.size());
    std::sort(bigs.begin(), bigs.end(), [](const Big& a, const Big& b){ return a.area > b.area; });
    for (size_t i = 0; i < bigs.size() && i < 15; i++) {
        const float* p = g_geoTris.data() + (size_t)bigs[i].tri * 9;
        printf("  tri %d area %.0f  v0=(%.0f %.0f %.0f) v1=(%.0f %.0f %.0f) v2=(%.0f %.0f %.0f)\n",
               bigs[i].tri, bigs[i].area, p[0],p[1],p[2], p[3],p[4],p[5], p[6],p[7],p[8]);
    }

    std::vector<GeoRef> refs(nTris);
    for (long i = 0; i < nTris; i++) {
        const float* p = g_geoTris.data() + (size_t)i * 9;
        refs[i].tri = (int)i;
        refs[i].c[0] = (p[0]+p[3]+p[6])/3.0f;
        refs[i].c[1] = (p[1]+p[4]+p[7])/3.0f;
        refs[i].c[2] = (p[2]+p[5]+p[8])/3.0f;
    }
    g_geoBvh.reserve((size_t)nTris * 2);
    GeoBuildBvh(refs, 0, (int)nTris, 0);
    g_geoLeafTris.resize(nTris);
    for (long i = 0; i < nTris; i++) g_geoLeafTris[i] = refs[i].tri;
    printf("bvh nodes %zu\n", g_geoBvh.size());

    int argi = 2;
    while (argi + 5 < argc) {
        float a[3], b[3];
        for (int k = 0; k < 3; k++) a[k] = (float)atof(argv[argi + k]);
        for (int k = 0; k < 3; k++) b[k] = (float)atof(argv[argi + 3 + k]);
        argi += 6;
        Hit h;
        if (GeoRayHitT(a, b, &h)) {
            float dx = b[0]-a[0], dy = b[1]-a[1], dz = b[2]-a[2];
            float len = sqrtf(dx*dx+dy*dy+dz*dz);
            float c = (h.nx*dx + h.ny*dy + h.nz*dz) / len;
            printf("ray (%.1f %.1f %.1f)->(%.1f %.1f %.1f) HIT t=%.2f tri=%d n=(%.2f %.2f %.2f) cos=%.3f\n",
                   a[0],a[1],a[2],b[0],b[1],b[2], h.t, h.tri, h.nx, h.ny, h.nz, c);
        } else {
            printf("ray (%.1f %.1f %.1f)->(%.1f %.1f %.1f) CLEAR\n", a[0],a[1],a[2],b[0],b[1],b[2]);
        }
    }
    return 0;
}
