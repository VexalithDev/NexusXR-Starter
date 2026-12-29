#define XR_USE_GRAPHICS_API_VULKAN
#include <vulkan/vulkan.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>

#include <iostream>
#include <vector>
#include <fstream>
#include <cstring>
#include <cmath>
#include <chrono>
#include <algorithm>
#include <csignal>
#include <atomic>
#define MINIAUDIO_IMPLEMENTATION
#include <miniaudio/miniaudio.h>

struct AudioState {
    std::atomic<float> chimeFreq{0.0f};
    std::atomic<float> chimeEnv{0.0f};
    std::atomic<float> sculptEnv{0.0f};
    std::atomic<float> windSpeed{0.0f};
    std::atomic<float> thudEnv{0.0f};
    float phase1 = 0.0f;
    float phase2 = 0.0f;
    float thudPhase = 0.0f;
    float lpNoise = 0.0f;
    uint32_t rng = 123456789u;
} g_audio;

static void triggerChime(float freq) {
    g_audio.chimeFreq.store(freq);
    g_audio.chimeEnv.store(1.0f);
}

static void audioCallback(ma_device* pDevice, void* pOutput, const void* pInput, ma_uint32 frameCount) {
    float* out = (float*)pOutput;
    float dt = 1.0f / 48000.0f;
    static float smoothWind = 0.0f;
    static float smoothSculpt = 0.0f;
    float targetWind = g_audio.windSpeed.load();
    float targetSculpt = g_audio.sculptEnv.load();
    float cFreq = g_audio.chimeFreq.load();
    float cEnv  = g_audio.chimeEnv.load();
    float tEnv  = g_audio.thudEnv.load();

    for (ma_uint32 i = 0; i < frameCount; ++i) {
        smoothWind += (targetWind - smoothWind) * 0.0008f;
        smoothSculpt += (targetSculpt - smoothSculpt) * 0.002f;
        float sample = 0.0f;

        // 1. Crystalline Wrist UI Chime
        if (cEnv > 0.001f) {
            g_audio.phase1 += cFreq * dt;
            if (g_audio.phase1 > 1.0f) g_audio.phase1 -= 1.0f;
            float tone = sinf(g_audio.phase1 * 6.2831853f) + 0.35f * sinf(g_audio.phase1 * 12.56637f);
            sample += tone * cEnv * 0.14f;
            cEnv *= 0.99985f;
        }

        // 2. Warm Sculpting Hum
        if (smoothSculpt > 0.001f) {
            g_audio.phase2 += 145.0f * dt;
            if (g_audio.phase2 > 1.0f) g_audio.phase2 -= 1.0f;
            sample += sinf(g_audio.phase2 * 6.2831853f) * smoothSculpt * 0.08f;
        }

        // 3. Zero-G Flight Wind Rush (Filtered Pink-ish Noise)
        g_audio.rng = g_audio.rng * 1664525u + 1013904223u;
        float white = ((float)(g_audio.rng >> 9) / 4194304.0f) - 1.0f;
        g_audio.lpNoise += (white - g_audio.lpNoise) * 0.035f;
        sample += g_audio.lpNoise * smoothWind * 0.22f;

        // 4. Gravity Landing Thud
        if (tEnv > 0.001f) {
            g_audio.thudPhase += (85.0f * tEnv + 55.0f) * dt;
            sample += sinf(g_audio.thudPhase * 6.2831853f) * tEnv * 0.45f;
            tEnv *= 0.99975f;
        }

        out[i * 2 + 0] = sample;
        out[i * 2 + 1] = sample;
    }
    g_audio.chimeEnv.store(cEnv);
    g_audio.thudEnv.store(tEnv);
}

#define CHECK_XR(res, msg) if (XR_FAILED(res)) { std::cerr << "XR Error: " << msg << " (" << res << ")\n"; exit(1); }
#define CHECK_VK(res, msg) if ((res) != VK_SUCCESS) { std::cerr << "VK Error: " << msg << " (" << res << ")\n"; exit(1); }

static volatile bool g_running = true;
void handleSigInt(int) { g_running = false; }

struct Vertex {
    glm::vec3 pos;
    glm::vec3 normal;
    glm::vec3 color;
};

struct PanelObj {
    glm::vec3 center;
    glm::vec3 halfExtents;
    glm::quat rot;
    glm::vec3 color;
};

static void appendOrientedBox(std::vector<Vertex>& verts, glm::vec3 center, glm::vec3 he, glm::quat rot, glm::vec3 color) {
    glm::vec3 lc[8] = {
        {-he.x,-he.y,-he.z},{he.x,-he.y,-he.z},{he.x,he.y,-he.z},{-he.x,he.y,-he.z},
        {-he.x,-he.y, he.z},{he.x,-he.y, he.z},{he.x,he.y, he.z},{-he.x,he.y, he.z}
    };
    glm::vec3 c[8];
    for (int i = 0; i < 8; ++i) c[i] = center + (rot * lc[i]);
    const int faces[6][4] = {{0,3,2,1},{4,5,6,7},{0,4,7,3},{1,2,6,5},{3,7,6,2},{0,1,5,4}};
    const glm::vec3 ln[6] = {{0,0,-1},{0,0,1},{-1,0,0},{1,0,0},{0,1,0},{0,-1,0}};
    for (int f = 0; f < 6; ++f) {
        glm::vec3 n = rot * ln[f];
        verts.push_back({c[faces[f][0]], n, color}); verts.push_back({c[faces[f][1]], n, color}); verts.push_back({c[faces[f][2]], n, color});
        verts.push_back({c[faces[f][0]], n, color}); verts.push_back({c[faces[f][2]], n, color}); verts.push_back({c[faces[f][3]], n, color});
    }
}

static float distanceToOBB(glm::vec3 p, const PanelObj& box) {
    glm::vec3 lp = glm::inverse(box.rot) * (p - box.center);
    glm::vec3 q = glm::abs(lp) - box.halfExtents;
    return glm::length(glm::max(q, glm::vec3(0.0f))) + std::min(std::max(q.x, std::max(q.y, q.z)), 0.0f);
}

struct PushConstants {
    glm::mat4 viewProj;
    glm::vec4 eyePos;
    glm::vec4 pointLight;
};

struct StrokeRing {
    glm::vec3 pts[12];
    glm::vec3 norms[12];
    bool valid = false;
};

static StrokeRing makeRing(glm::vec3 center, glm::vec3 dir, glm::vec3 refUp, float radius) {
    StrokeRing ring;
    glm::vec3 right = glm::cross(dir, refUp);
    if (glm::length(right) < 1e-4f) {
        glm::vec3 alt = (fabs(dir.y) < 0.9f) ? glm::vec3(0, 1, 0) : glm::vec3(1, 0, 0);
        right = glm::cross(dir, alt);
    }
    right = glm::normalize(right);
    glm::vec3 ortho = glm::cross(right, dir);
    for (int i = 0; i < 12; ++i) {
        float ang = (float)i / 12.0f * 6.2831853f;
        glm::vec3 n = cosf(ang) * right + sinf(ang) * ortho;
        ring.norms[i] = n;
        ring.pts[i] = center + n * radius;
    }
    ring.valid = true;
    return ring;
}

static void appendWeldedSegment(std::vector<Vertex>& verts, StrokeRing& prevRing, glm::vec3 a, glm::vec3 b, float radius, glm::vec3 color) {
    glm::vec3 axis = b - a;
    float len = glm::length(axis);
    if (len < 1e-5f) return;
    glm::vec3 dir = axis / len;

    if (!prevRing.valid) {
        glm::vec3 up = (fabs(dir.y) < 0.9f) ? glm::vec3(0, 1, 0) : glm::vec3(1, 0, 0);
        prevRing = makeRing(a, dir, up, radius);
        for (int i = 0; i < 12; ++i) {
            int next = (i + 1) % 12;
            verts.push_back({a, -dir, color});
            verts.push_back({prevRing.pts[next], prevRing.norms[next], color});
            verts.push_back({prevRing.pts[i], prevRing.norms[i], color});
        }
    }

    glm::vec3 prevUp = prevRing.norms[3];
    StrokeRing curRing = makeRing(b, dir, prevUp, radius);

    for (int i = 0; i < 12; ++i) {
        int next = (i + 1) % 12;
        verts.push_back({prevRing.pts[i], prevRing.norms[i], color});
        verts.push_back({prevRing.pts[next], prevRing.norms[next], color});
        verts.push_back({curRing.pts[next], curRing.norms[next], color});

        verts.push_back({prevRing.pts[i], prevRing.norms[i], color});
        verts.push_back({curRing.pts[next], curRing.norms[next], color});
        verts.push_back({curRing.pts[i], curRing.norms[i], color});
    }
    prevRing = curRing;
}

static void appendBox(std::vector<Vertex>& verts, glm::vec3 bMin, glm::vec3 bMax, glm::vec3 color) {
    glm::vec3 c[8] = {
        {bMin.x, bMin.y, bMin.z}, {bMax.x, bMin.y, bMin.z},
        {bMax.x, bMax.y, bMin.z}, {bMin.x, bMax.y, bMin.z},
        {bMin.x, bMin.y, bMax.z}, {bMax.x, bMin.y, bMax.z},
        {bMax.x, bMax.y, bMax.z}, {bMin.x, bMax.y, bMax.z}
    };
    const int faces[6][4] = {
        {0, 3, 2, 1}, {4, 5, 6, 7},
        {0, 4, 7, 3}, {1, 2, 6, 5},
        {3, 7, 6, 2}, {0, 1, 5, 4}
    };
    const glm::vec3 norms[6] = {
        {0, 0, -1}, {0, 0, 1}, {-1, 0, 0}, {1, 0, 0}, {0, 1, 0}, {0, -1, 0}
    };
    for (int f = 0; f < 6; ++f) {
        verts.push_back({c[faces[f][0]], norms[f], color});
        verts.push_back({c[faces[f][1]], norms[f], color});
        verts.push_back({c[faces[f][2]], norms[f], color});
        verts.push_back({c[faces[f][0]], norms[f], color});
        verts.push_back({c[faces[f][2]], norms[f], color});
        verts.push_back({c[faces[f][3]], norms[f], color});
    }
}

static void appendText3D(std::vector<Vertex>& verts, const std::string& text, glm::vec3 origin, glm::vec3 rightDir, glm::vec3 upDir, float scale, glm::vec3 col) {
    // Clean 5x7 bitmap glyphs for uppercase letters, digits, and punctuation
    auto getGlyph = [](char ch) -> const uint8_t* {
        static const uint8_t G_SPACE[7] = {0,0,0,0,0,0,0};
        static const uint8_t G_A[7] = {14,17,17,31,17,17,17};
        static const uint8_t G_B[7] = {30,17,17,30,17,17,30};
        static const uint8_t G_C[7] = {14,17,16,16,16,17,14};
        static const uint8_t G_D[7] = {28,18,17,17,17,18,28};
        static const uint8_t G_E[7] = {31,16,16,30,16,16,31};
        static const uint8_t G_F[7] = {31,16,16,30,16,16,16};
        static const uint8_t G_G[7] = {14,17,16,23,17,17,15};
        static const uint8_t G_H[7] = {17,17,17,31,17,17,17};
        static const uint8_t G_I[7] = {14,4,4,4,4,4,14};
        static const uint8_t G_K[7] = {17,18,20,24,20,18,17};
        static const uint8_t G_L[7] = {16,16,16,16,16,16,31};
        static const uint8_t G_M[7] = {17,27,21,21,17,17,17};
        static const uint8_t G_N[7] = {17,25,21,19,17,17,17};
        static const uint8_t G_O[7] = {14,17,17,17,17,17,14};
        static const uint8_t G_P[7] = {30,17,17,30,16,16,16};
        static const uint8_t G_R[7] = {30,17,17,30,20,18,17};
        static const uint8_t G_S[7] = {15,16,16,14,1,1,30};
        static const uint8_t G_T[7] = {31,4,4,4,4,4,4};
        static const uint8_t G_U[7] = {17,17,17,17,17,17,14};
        static const uint8_t G_V[7] = {17,17,17,17,17,10,4};
        static const uint8_t G_W[7] = {17,17,17,21,21,27,17};
        static const uint8_t G_Y[7] = {17,17,10,4,4,4,4};
        static const uint8_t G_1[7] = {4,12,4,4,4,4,14};
        static const uint8_t G_2[7] = {14,17,1,2,4,8,31};
        static const uint8_t G_3[7] = {30,1,1,14,1,1,30};
        static const uint8_t G_COLON[7] = {0,4,4,0,4,4,0};
        static const uint8_t G_SLASH[7] = {1,2,2,4,8,8,16};
        switch (ch) {
            case 'A': return G_A; case 'B': return G_B; case 'C': return G_C;
            case 'D': return G_D; case 'E': return G_E; case 'F': return G_F;
            case 'G': return G_G; case 'H': return G_H; case 'I': return G_I;
            case 'K': return G_K; case 'L': return G_L; case 'M': return G_M;
            case 'N': return G_N; case 'O': return G_O; case 'P': return G_P;
            case 'R': return G_R; case 'S': return G_S; case 'T': return G_T;
            case 'U': return G_U; case 'V': return G_V; case 'W': return G_W;
            case 'Y': return G_Y; case '1': return G_1; case '2': return G_2;
            case '3': return G_3; case ':': return G_COLON; case '/': return G_SLASH;
            default: return G_SPACE;
        }
    };
    float totalW = text.size() * 6.0f * scale;
    glm::vec3 cursor = origin - rightDir * (totalW * 0.5f);
    glm::quat rot = glm::quatLookAt(-glm::normalize(glm::cross(rightDir, upDir)), upDir);
    for (char ch : text) {
        const uint8_t* rows = getGlyph(ch);
        for (int r = 0; r < 7; ++r) {
            for (int bit = 0; bit < 5; ++bit) {
                if (rows[r] & (1 << (4 - bit))) {
                    glm::vec3 p = cursor + rightDir * (bit * scale) + upDir * ((6 - r) * scale);
                    appendOrientedBox(verts, p, glm::vec3(scale * 0.46f), rot, col);
                }
            }
        }
        cursor += rightDir * (6.0f * scale);
    }
}

static void appendSphere(std::vector<Vertex>& verts, glm::vec3 center, float radius, glm::vec3 color) {
    const glm::vec3 dirs[6] = {
        {1,0,0}, {-1,0,0}, {0,1,0}, {0,-1,0}, {0,0,1}, {0,0,-1}
    };
    const int tris[8][3] = {
        {0,2,4}, {4,2,1}, {1,2,5}, {5,2,0},
        {4,3,0}, {1,3,4}, {5,3,1}, {0,3,5}
    };
    for (int t = 0; t < 8; ++t) {
        glm::vec3 v0 = dirs[tris[t][0]];
        glm::vec3 v1 = dirs[tris[t][1]];
        glm::vec3 v2 = dirs[tris[t][2]];
        glm::vec3 n = glm::normalize(glm::cross(v1 - v0, v2 - v0));
        verts.push_back({center + v0 * radius, n, color});
        verts.push_back({center + v1 * radius, n, color});
        verts.push_back({center + v2 * radius, n, color});
    }
}

static void exportOBJ(const std::vector<Vertex>& tubeVerts, const std::vector<PanelObj>& panels, const std::string& path) {
    std::vector<Vertex> all = tubeVerts;
    for (const auto& p : panels) appendOrientedBox(all, p.center, p.halfExtents, p.rot, p.color);
    std::ofstream out(path);
    if (!out.is_open()) return;
    out << "# NexusWorld Exported 3D Mesh\n";
    for (const auto& v : all) out << "v " << v.pos.x << " " << v.pos.y << " " << v.pos.z << "\n";
    for (size_t i = 0; i + 2 < all.size(); i += 3) {
        out << "f " << (i + 1) << " " << (i + 2) << " " << (i + 3) << "\n";
    }
    std::cout << "Exported 3D CAD/Print mesh (" << (all.size() / 3) << " triangles) to " << path << "\n";
}

static void loadPodOBJ(std::vector<Vertex>& outVerts, const std::string& path) {
    std::ifstream in(path);
    if (!in.is_open()) { std::cout << "No CAD pod found at " << path << "\n"; return; }
    std::vector<glm::vec3> rawPos;
    std::string line;
    // Rotate FreeCAD Z-up (mm) -> OpenXR Y-up (meters) and place 1.5m in front of start
    auto toWorld = [](glm::vec3 p) {
        return glm::vec3((p.y - 533.4f) * 0.001f, p.z * 0.001f, (p.x - 1473.2f) * 0.001f - 1.2f);
    };
    while (std::getline(in, line)) {
        if (line.rfind("v ", 0) == 0) {
            glm::vec3 v;
            if (sscanf(line.c_str() + 2, "%f %f %f", &v.x, &v.y, &v.z) == 3) rawPos.push_back(toWorld(v));
        } else if (line.rfind("f ", 0) == 0) {
            int i0, i1, i2;
            // Handle "f v1 v2 v3" or "f v1/vt1/vn1 ..."
            std::vector<int> idx;
            const char* ptr = line.c_str() + 2;
            while (*ptr) {
                while (*ptr == ' ') ptr++;
                if (!*ptr) break;
                int vIdx = atoi(ptr);
                if (vIdx > 0) idx.push_back(vIdx - 1);
                while (*ptr && *ptr != ' ') ptr++;
            }
            for (size_t k = 1; k + 1 < idx.size(); ++k) {
                if (idx[0] < (int)rawPos.size() && idx[k] < (int)rawPos.size() && idx[k+1] < (int)rawPos.size()) {
                    glm::vec3 a = rawPos[idx[0]], b = rawPos[idx[k]], d = rawPos[idx[k+1]];
                    glm::vec3 n = glm::cross(b - a, d - a);
                    if (glm::length(n) > 1e-7f) n = glm::normalize(n); else n = glm::vec3(0, 1, 0);
                    glm::vec3 col = (a.y > 0.72f && a.z > -2.1f) ? glm::vec3(0.05f, 0.85f, 1.0f) : glm::vec3(0.22f, 0.25f, 0.32f);
                    outVerts.push_back({a, n, col});
                    outVerts.push_back({b, n, col});
                    outVerts.push_back({d, n, col});
                }
            }
        }
    }
    std::cout << "Loaded 1:1 CAD Pod Prototype (" << (outVerts.size() / 3) << " triangles) from " << path << "\n";
}

// Procedural 3D Rolling Terrain Height Function (flat spawn clearing at 0,0 -> hills & valleys outward)
static float getTerrainHeight(float x, float z) {
    float r = sqrtf(x * x + z * z);
    float spawnFlatten = glm::smoothstep(3.5f, 14.0f, r);
    float h = sinf(x * 0.07f) * cosf(z * 0.07f) * 3.8f
            + sinf(x * 0.19f + 1.2f) * sinf(z * 0.17f) * 1.4f
            + cosf((x + z) * 0.03f) * 4.5f;
    float finalH = h * spawnFlatten;
    return std::max(finalH, -0.38f); // Water level sits at y = -0.38m
}

static glm::vec3 getTerrainNormal(float x, float z) {
    float e = 0.25f;
    float hL = getTerrainHeight(x - e, z);
    float hR = getTerrainHeight(x + e, z);
    float hD = getTerrainHeight(x, z - e);
    float hU = getTerrainHeight(x, z + e);
    return glm::normalize(glm::vec3(hL - hR, 2.0f * e, hD - hU));
}

static void buildTerrainAndSkyIslands(std::vector<Vertex>& outVerts, std::vector<PanelObj>& skyIslandCols) {
    glm::vec3 terrainMarker(0.01f, 0.82f, 0.40f);
    const int GRID = 110;
    const float STEP = 3.0f; // 330m x 330m rolling landscape
    float halfSpan = (GRID * STEP) * 0.5f;

    for (int gz = 0; gz < GRID; ++gz) {
        for (int gx = 0; gx < GRID; ++gx) {
            float x0 = -halfSpan + gx * STEP;
            float z0 = -halfSpan + gz * STEP;
            float x1 = x0 + STEP;
            float z1 = z0 + STEP;

            glm::vec3 p00(x0, getTerrainHeight(x0, z0), z0);
            glm::vec3 p10(x1, getTerrainHeight(x1, z0), z0);
            glm::vec3 p11(x1, getTerrainHeight(x1, z1), z1);
            glm::vec3 p01(x0, getTerrainHeight(x0, z1), z1);

            glm::vec3 n00 = getTerrainNormal(x0, z0);
            glm::vec3 n10 = getTerrainNormal(x1, z0);
            glm::vec3 n11 = getTerrainNormal(x1, z1);
            glm::vec3 n01 = getTerrainNormal(x0, z1);

            outVerts.push_back({p00, n00, terrainMarker});
            outVerts.push_back({p10, n10, terrainMarker});
            outVerts.push_back({p11, n11, terrainMarker});

            outVerts.push_back({p00, n00, terrainMarker});
            outVerts.push_back({p11, n11, terrainMarker});
            outVerts.push_back({p01, n01, terrainMarker});
        }
    }

    // Add 3 Floating Sky Islands you can fly up to, land on, and build houses on!
    struct IslandSpec { glm::vec3 pos; glm::vec3 halfExt; };
    IslandSpec islands[3] = {
        {{  0.0f, 10.0f, -18.0f}, {5.5f, 0.6f, 5.5f}},
        {{ 22.0f, 22.0f, -35.0f}, {7.5f, 0.8f, 7.5f}},
        {{-26.0f, 34.0f, -25.0f}, {9.0f, 1.0f, 9.0f}}
    };
    for (const auto& isl : islands) {
        appendOrientedBox(outVerts, isl.pos, isl.halfExt, glm::quat(1,0,0,0), terrainMarker);
        // Tapered rocky underside cone
        glm::vec3 tip = isl.pos - glm::vec3(0.0f, isl.halfExt.x * 0.9f, 0.0f);
        glm::vec3 c[4] = {
            isl.pos + glm::vec3(-isl.halfExt.x, -isl.halfExt.y, -isl.halfExt.z),
            isl.pos + glm::vec3( isl.halfExt.x, -isl.halfExt.y, -isl.halfExt.z),
            isl.pos + glm::vec3( isl.halfExt.x, -isl.halfExt.y,  isl.halfExt.z),
            isl.pos + glm::vec3(-isl.halfExt.x, -isl.halfExt.y,  isl.halfExt.z)
        };
        for (int s = 0; s < 4; ++s) {
            int nxt = (s + 1) % 4;
            glm::vec3 fn = glm::normalize(glm::cross(c[nxt] - c[s], tip - c[s]));
            outVerts.push_back({c[s], fn, terrainMarker});
            outVerts.push_back({c[nxt], fn, terrainMarker});
            outVerts.push_back({tip, fn, terrainMarker});
        }
        skyIslandCols.push_back({isl.pos, isl.halfExt, glm::quat(1,0,0,0), terrainMarker});
    }
}

struct PhysicsOrb {
    glm::vec3 pos;
    glm::vec3 vel;
    glm::vec3 color;
    float radius;
    int heldByHand; // -1 = free, 0 = left, 1 = right
};
static std::vector<PhysicsOrb> g_physOrbs;
static glm::vec3 prevLeftPalm(0.0f), prevRightPalm(0.0f);

static void saveWorldData(const std::vector<Vertex>& tubeVerts, const std::vector<PanelObj>& panels, const std::string& path) {
    std::ofstream out(path, std::ios::binary);
    if (!out.is_open()) return;
    uint32_t vCount = (uint32_t)tubeVerts.size();
    uint32_t pCount = (uint32_t)panels.size();
    out.write((char*)&vCount, sizeof(vCount));
    if (vCount > 0) out.write((char*)tubeVerts.data(), vCount * sizeof(Vertex));
    out.write((char*)&pCount, sizeof(pCount));
    if (pCount > 0) out.write((char*)panels.data(), pCount * sizeof(PanelObj));
    std::cout << "Saved " << vCount << " tube vertices & " << pCount << " panels to " << path << "\n";
}

static void loadWorldData(std::vector<Vertex>& tubeVerts, std::vector<PanelObj>& panels, const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) return;
    uint32_t vCount = 0, pCount = 0;
    in.read((char*)&vCount, sizeof(vCount));
    tubeVerts.resize(vCount);
    if (vCount > 0) in.read((char*)tubeVerts.data(), vCount * sizeof(Vertex));
    if (in.read((char*)&pCount, sizeof(pCount))) {
        panels.resize(pCount);
        if (pCount > 0) in.read((char*)panels.data(), pCount * sizeof(PanelObj));
    }
    std::cout << "Loaded " << vCount << " tube vertices & " << pCount << " panels from " << path << "\n";
}

static std::vector<char> readFile(const std::string& filename) {
    std::ifstream file(filename, std::ios::ate | std::ios::binary);
    if (!file.is_open()) { std::cerr << "Failed to open: " << filename << "\n"; exit(1); }
    size_t size = (size_t)file.tellg();
    std::vector<char> buffer(size);
    file.seekg(0);
    file.read(buffer.data(), size);
    return buffer;
}

static glm::mat4 createProjection(const XrFovf& fov, float nearZ, float farZ) {
    float tanLeft = tanf(fov.angleLeft);
    float tanRight = tanf(fov.angleRight);
    float tanDown = tanf(fov.angleDown);
    float tanUp = tanf(fov.angleUp);
    float width = tanRight - tanLeft;
    float height = tanUp - tanDown;
    glm::mat4 m(0.0f);
    m[0][0] = 2.0f / width;
    m[1][1] = -2.0f / height;
    m[2][0] = (tanRight + tanLeft) / width;
    m[2][1] = (tanUp + tanDown) / height;
    m[2][2] = -farZ / (farZ - nearZ);
    m[2][3] = -1.0f;
    m[3][2] = -(farZ * nearZ) / (farZ - nearZ);
    return m;
}

static uint32_t findMemoryType(VkPhysicalDevice physDevice, uint32_t typeFilter, VkMemoryPropertyFlags props) {
    VkPhysicalDeviceMemoryProperties memProps;
    vkGetPhysicalDeviceMemoryProperties(physDevice, &memProps);
    for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
        if ((typeFilter & (1 << i)) && (memProps.memoryTypes[i].propertyFlags & props) == props) return i;
    }
    return 0;
}

int main() {
    signal(SIGINT, handleSigInt);
    ma_device_config audioCfg = ma_device_config_init(ma_device_type_playback);
    audioCfg.playback.format   = ma_format_f32;
    audioCfg.playback.channels = 2;
    audioCfg.sampleRate        = 48000;
    audioCfg.dataCallback      = audioCallback;
    ma_device audioDev;
    bool audioReady = (ma_device_init(NULL, &audioCfg, &audioDev) == MA_SUCCESS);
    if (audioReady) ma_device_start(&audioDev);
    std::cout << "=== NexusWorld Architecture, Grab & Gravity Engine Starting ===\n";

    std::vector<Vertex> tubeVerts;
    std::vector<PanelObj> panels;
    struct UndoEntry { size_t tubeVertIdx; size_t panelIdx; };
    std::vector<UndoEntry> undoHistory;

    loadWorldData(tubeVerts, panels, "worlds/world_1.nexus");

    const char* xrExts[] = { XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME, XR_EXT_HAND_TRACKING_EXTENSION_NAME };
    XrInstanceCreateInfo instInfo{XR_TYPE_INSTANCE_CREATE_INFO};
    strcpy(instInfo.applicationInfo.applicationName, "NexusWorld");
    instInfo.applicationInfo.applicationVersion = 1;
    strcpy(instInfo.applicationInfo.engineName, "NexusEngine");
    instInfo.applicationInfo.engineVersion = 1;
    instInfo.applicationInfo.apiVersion = XR_API_VERSION_1_0;
    instInfo.enabledExtensionCount = 2;
    instInfo.enabledExtensionNames = xrExts;

    XrInstance xrInstance;
    CHECK_XR(xrCreateInstance(&instInfo, &xrInstance), "xrCreateInstance");

    XrSystemGetInfo sysInfo{XR_TYPE_SYSTEM_GET_INFO};
    sysInfo.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    XrSystemId systemId;
    CHECK_XR(xrGetSystem(xrInstance, &sysInfo, &systemId), "xrGetSystem");

    PFN_xrGetVulkanGraphicsRequirements2KHR pfnGetVkReq2 = nullptr;
    xrGetInstanceProcAddr(xrInstance, "xrGetVulkanGraphicsRequirements2KHR", (PFN_xrVoidFunction*)&pfnGetVkReq2);
    XrGraphicsRequirementsVulkan2KHR vkReq{XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN2_KHR};
    pfnGetVkReq2(xrInstance, systemId, &vkReq);

    VkApplicationInfo appInfo{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    appInfo.pApplicationName = "NexusWorld";
    appInfo.apiVersion = VK_API_VERSION_1_2;

    VkInstanceCreateInfo vkInstInfo{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    vkInstInfo.pApplicationInfo = &appInfo;

    XrVulkanInstanceCreateInfoKHR xrVkInstInfo{XR_TYPE_VULKAN_INSTANCE_CREATE_INFO_KHR};
    xrVkInstInfo.systemId = systemId;
    xrVkInstInfo.pfnGetInstanceProcAddr = &vkGetInstanceProcAddr;
    xrVkInstInfo.vulkanCreateInfo = &vkInstInfo;

    PFN_xrCreateVulkanInstanceKHR pfnCreateVkInst = nullptr;
    xrGetInstanceProcAddr(xrInstance, "xrCreateVulkanInstanceKHR", (PFN_xrVoidFunction*)&pfnCreateVkInst);
    VkInstance vkInstance;
    VkResult vkRes;
    CHECK_XR(pfnCreateVkInst(xrInstance, &xrVkInstInfo, &vkInstance, &vkRes), "xrCreateVulkanInstanceKHR");

    XrVulkanGraphicsDeviceGetInfoKHR devGetInfo{XR_TYPE_VULKAN_GRAPHICS_DEVICE_GET_INFO_KHR};
    devGetInfo.systemId = systemId;
    devGetInfo.vulkanInstance = vkInstance;
    PFN_xrGetVulkanGraphicsDevice2KHR pfnGetVkDev2 = nullptr;
    xrGetInstanceProcAddr(xrInstance, "xrGetVulkanGraphicsDevice2KHR", (PFN_xrVoidFunction*)&pfnGetVkDev2);
    VkPhysicalDevice physDevice;
    CHECK_XR(pfnGetVkDev2(xrInstance, &devGetInfo, &physDevice), "xrGetVulkanGraphicsDevice2KHR");

    uint32_t qCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physDevice, &qCount, nullptr);
    std::vector<VkQueueFamilyProperties> qProps(qCount);
    vkGetPhysicalDeviceQueueFamilyProperties(physDevice, &qCount, qProps.data());
    uint32_t gfxQueueFamily = 0;
    for (uint32_t i = 0; i < qCount; ++i) {
        if (qProps[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { gfxQueueFamily = i; break; }
    }

    float qPriority = 1.0f;
    VkDeviceQueueCreateInfo qInfo{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qInfo.queueFamilyIndex = gfxQueueFamily;
    qInfo.queueCount = 1;
    qInfo.pQueuePriorities = &qPriority;

    VkDeviceCreateInfo devInfo{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    devInfo.queueCreateInfoCount = 1;
    devInfo.pQueueCreateInfos = &qInfo;

    XrVulkanDeviceCreateInfoKHR xrVkDevInfo{XR_TYPE_VULKAN_DEVICE_CREATE_INFO_KHR};
    xrVkDevInfo.systemId = systemId;
    xrVkDevInfo.pfnGetInstanceProcAddr = &vkGetInstanceProcAddr;
    xrVkDevInfo.vulkanPhysicalDevice = physDevice;
    xrVkDevInfo.vulkanCreateInfo = &devInfo;

    PFN_xrCreateVulkanDeviceKHR pfnCreateVkDev = nullptr;
    xrGetInstanceProcAddr(xrInstance, "xrCreateVulkanDeviceKHR", (PFN_xrVoidFunction*)&pfnCreateVkDev);
    VkDevice device;
    CHECK_XR(pfnCreateVkDev(xrInstance, &xrVkDevInfo, &device, &vkRes), "xrCreateVulkanDeviceKHR");

    VkQueue gfxQueue;
    vkGetDeviceQueue(device, gfxQueueFamily, 0, &gfxQueue);

    XrGraphicsBindingVulkan2KHR gfxBinding{XR_TYPE_GRAPHICS_BINDING_VULKAN2_KHR};
    gfxBinding.instance = vkInstance;
    gfxBinding.physicalDevice = physDevice;
    gfxBinding.device = device;
    gfxBinding.queueFamilyIndex = gfxQueueFamily;
    gfxBinding.queueIndex = 0;

    XrSessionCreateInfo sessInfo{XR_TYPE_SESSION_CREATE_INFO};
    sessInfo.next = &gfxBinding;
    sessInfo.systemId = systemId;
    XrSession session;
    CHECK_XR(xrCreateSession(xrInstance, &sessInfo, &session), "xrCreateSession");

    XrReferenceSpaceCreateInfo spaceInfo{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    spaceInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    spaceInfo.poseInReferenceSpace.orientation.w = 1.0f;
    XrSpace appSpace;
    CHECK_XR(xrCreateReferenceSpace(session, &spaceInfo, &appSpace), "xrCreateReferenceSpace");

    PFN_xrCreateHandTrackerEXT pfnCreateHandTracker = nullptr;
    PFN_xrLocateHandJointsEXT pfnLocateHandJoints = nullptr;
    xrGetInstanceProcAddr(xrInstance, "xrCreateHandTrackerEXT", (PFN_xrVoidFunction*)&pfnCreateHandTracker);
    xrGetInstanceProcAddr(xrInstance, "xrLocateHandJointsEXT", (PFN_xrVoidFunction*)&pfnLocateHandJoints);

    XrHandTrackerEXT handTrackers[2]{XR_NULL_HANDLE, XR_NULL_HANDLE};
    if (pfnCreateHandTracker) {
        for (int i = 0; i < 2; ++i) {
            XrHandTrackerCreateInfoEXT htInfo{XR_TYPE_HAND_TRACKER_CREATE_INFO_EXT};
            htInfo.hand = (i == 0) ? XR_HAND_LEFT_EXT : XR_HAND_RIGHT_EXT;
            htInfo.handJointSet = XR_HAND_JOINT_SET_DEFAULT_EXT;
            pfnCreateHandTracker(session, &htInfo, &handTrackers[i]);
        }
    }

    uint32_t viewCount = 0;
    xrEnumerateViewConfigurationViews(xrInstance, systemId, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &viewCount, nullptr);
    std::vector<XrViewConfigurationView> configViews(viewCount, {XR_TYPE_VIEW_CONFIGURATION_VIEW});
    xrEnumerateViewConfigurationViews(xrInstance, systemId, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, viewCount, &viewCount, configViews.data());

    uint32_t fmtCount = 0;
    xrEnumerateSwapchainFormats(session, 0, &fmtCount, nullptr);
    std::vector<int64_t> formats(fmtCount);
    xrEnumerateSwapchainFormats(session, fmtCount, &fmtCount, formats.data());
    VkFormat colorFormat = VK_FORMAT_R8G8B8A8_SRGB;
    for (int64_t f : formats) {
        if (f == VK_FORMAT_B8G8R8A8_SRGB || f == VK_FORMAT_R8G8B8A8_SRGB) { colorFormat = (VkFormat)f; break; }
    }
    VkFormat depthFormat = VK_FORMAT_D32_SFLOAT;

    struct EyeSwapchain {
        XrSwapchain handle;
        uint32_t width, height;
        std::vector<XrSwapchainImageVulkan2KHR> images;
        std::vector<VkImageView> views;
        VkImage depthImage;
        VkDeviceMemory depthMem;
        VkImageView depthView;
        std::vector<VkFramebuffer> framebuffers;
    };
    std::vector<EyeSwapchain> swapchains(viewCount);

    VkAttachmentDescription attachments[2]{};
    attachments[0].format = colorFormat;
    attachments[0].samples = VK_SAMPLE_COUNT_1_BIT;
    attachments[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    attachments[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachments[0].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    attachments[0].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    attachments[1].format = depthFormat;
    attachments[1].samples = VK_SAMPLE_COUNT_1_BIT;
    attachments[1].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    attachments[1].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachments[1].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    attachments[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

    VkAttachmentReference colorRef{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkAttachmentReference depthRef{1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &colorRef;
    subpass.pDepthStencilAttachment = &depthRef;

    VkRenderPassCreateInfo rpInfo{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rpInfo.attachmentCount = 2;
    rpInfo.pAttachments = attachments;
    rpInfo.subpassCount = 1;
    rpInfo.pSubpasses = &subpass;
    VkRenderPass renderPass;
    CHECK_VK(vkCreateRenderPass(device, &rpInfo, nullptr, &renderPass), "vkCreateRenderPass");

    for (uint32_t i = 0; i < viewCount; ++i) {
        swapchains[i].width = configViews[i].recommendedImageRectWidth;
        swapchains[i].height = configViews[i].recommendedImageRectHeight;

        XrSwapchainCreateInfo scInfo{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        scInfo.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
        scInfo.format = colorFormat;
        scInfo.sampleCount = 1;
        scInfo.width = swapchains[i].width;
        scInfo.height = swapchains[i].height;
        scInfo.faceCount = 1;
        scInfo.arraySize = 1;
        scInfo.mipCount = 1;
        CHECK_XR(xrCreateSwapchain(session, &scInfo, &swapchains[i].handle), "xrCreateSwapchain");

        VkImageCreateInfo dImgInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        dImgInfo.imageType = VK_IMAGE_TYPE_2D;
        dImgInfo.format = depthFormat;
        dImgInfo.extent = {swapchains[i].width, swapchains[i].height, 1};
        dImgInfo.mipLevels = 1; dImgInfo.arrayLayers = 1;
        dImgInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        dImgInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        dImgInfo.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
        CHECK_VK(vkCreateImage(device, &dImgInfo, nullptr, &swapchains[i].depthImage), "depthImage");

        VkMemoryRequirements dMemReq;
        vkGetImageMemoryRequirements(device, swapchains[i].depthImage, &dMemReq);
        VkMemoryAllocateInfo dAlloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, dMemReq.size,
            findMemoryType(physDevice, dMemReq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
        CHECK_VK(vkAllocateMemory(device, &dAlloc, nullptr, &swapchains[i].depthMem), "depthMem");
        vkBindImageMemory(device, swapchains[i].depthImage, swapchains[i].depthMem, 0);

        VkImageViewCreateInfo dViewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        dViewInfo.image = swapchains[i].depthImage;
        dViewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        dViewInfo.format = depthFormat;
        dViewInfo.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
        CHECK_VK(vkCreateImageView(device, &dViewInfo, nullptr, &swapchains[i].depthView), "depthView");

        uint32_t imgCount = 0;
        xrEnumerateSwapchainImages(swapchains[i].handle, 0, &imgCount, nullptr);
        swapchains[i].images.resize(imgCount, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR});
        xrEnumerateSwapchainImages(swapchains[i].handle, imgCount, &imgCount, (XrSwapchainImageBaseHeader*)swapchains[i].images.data());

        swapchains[i].views.resize(imgCount);
        swapchains[i].framebuffers.resize(imgCount);
        for (uint32_t j = 0; j < imgCount; ++j) {
            VkImageViewCreateInfo ivInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            ivInfo.image = swapchains[i].images[j].image;
            ivInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
            ivInfo.format = colorFormat;
            ivInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            CHECK_VK(vkCreateImageView(device, &ivInfo, nullptr, &swapchains[i].views[j]), "vkCreateImageView");

            VkImageView fbAtts[2]{swapchains[i].views[j], swapchains[i].depthView};
            VkFramebufferCreateInfo fbInfo{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
            fbInfo.renderPass = renderPass;
            fbInfo.attachmentCount = 2;
            fbInfo.pAttachments = fbAtts;
            fbInfo.width = swapchains[i].width;
            fbInfo.height = swapchains[i].height;
            fbInfo.layers = 1;
            CHECK_VK(vkCreateFramebuffer(device, &fbInfo, nullptr, &swapchains[i].framebuffers[j]), "vkCreateFramebuffer");
        }
    }

    const size_t MAX_VERTS = 1000000;
    VkBuffer vtxBuffer;
    VkBufferCreateInfo vbInfo{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, MAX_VERTS * sizeof(Vertex), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, VK_SHARING_MODE_EXCLUSIVE};
    CHECK_VK(vkCreateBuffer(device, &vbInfo, nullptr, &vtxBuffer), "vkCreateBuffer");

    VkMemoryRequirements vbMemReq;
    vkGetBufferMemoryRequirements(device, vtxBuffer, &vbMemReq);
    VkMemoryAllocateInfo vbAlloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, vbMemReq.size,
        findMemoryType(physDevice, vbMemReq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
    VkDeviceMemory vtxMem;
    CHECK_VK(vkAllocateMemory(device, &vbAlloc, nullptr, &vtxMem), "vkAllocateMemory");
    vkBindBufferMemory(device, vtxBuffer, vtxMem, 0);

    Vertex* mappedVerts = nullptr;
    vkMapMemory(device, vtxMem, 0, vbInfo.size, 0, (void**)&mappedVerts);

    std::vector<Vertex> terrainVerts;
    std::vector<PanelObj> skyIslandCols;
    buildTerrainAndSkyIslands(terrainVerts, skyIslandCols);
    size_t staticFloorCount = terrainVerts.size();
    memcpy(&mappedVerts[0], terrainVerts.data(), staticFloorCount * sizeof(Vertex));

    if (!tubeVerts.empty()) {
        size_t copyCount = std::min(tubeVerts.size(), MAX_VERTS - 10000);
        memcpy(&mappedVerts[staticFloorCount], tubeVerts.data(), copyCount * sizeof(Vertex));
    }

    VkPushConstantRange pcRange{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(PushConstants)};
    VkPipelineLayoutCreateInfo plInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 0, nullptr, 1, &pcRange};
    VkPipelineLayout pipeLayout;
    CHECK_VK(vkCreatePipelineLayout(device, &plInfo, nullptr, &pipeLayout), "vkCreatePipelineLayout");

    auto vertCode = readFile("shaders/mesh.vert.spv");
    auto fragCode = readFile("shaders/mesh.frag.spv");
    VkShaderModuleCreateInfo smVert{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, vertCode.size(), (uint32_t*)vertCode.data()};
    VkShaderModuleCreateInfo smFrag{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, fragCode.size(), (uint32_t*)fragCode.data()};
    VkShaderModule vertMod, fragMod;
    CHECK_VK(vkCreateShaderModule(device, &smVert, nullptr, &vertMod), "vertShader");
    CHECK_VK(vkCreateShaderModule(device, &smFrag, nullptr, &fragMod), "fragShader");

    VkPipelineShaderStageCreateInfo stages[2]{
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vertMod, "main"},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fragMod, "main"}
    };

    VkVertexInputBindingDescription vtxBind{0, sizeof(Vertex), VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription vtxAttrs[3]{
        {0, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(Vertex, pos)},
        {1, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(Vertex, normal)},
        {2, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(Vertex, color)}
    };
    VkPipelineVertexInputStateCreateInfo viState{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, nullptr, 0, 1, &vtxBind, 3, vtxAttrs};
    VkPipelineInputAssemblyStateCreateInfo iaState{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, nullptr, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE};
    VkPipelineViewportStateCreateInfo vpState{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, nullptr, 0, 1, nullptr, 1, nullptr};
    VkPipelineRasterizationStateCreateInfo rsState{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rsState.polygonMode = VK_POLYGON_MODE_FILL; rsState.cullMode = VK_CULL_MODE_NONE; rsState.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo msState{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, nullptr, 0, VK_SAMPLE_COUNT_1_BIT};
    VkPipelineDepthStencilStateCreateInfo dsState{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    dsState.depthTestEnable = VK_TRUE;
    dsState.depthWriteEnable = VK_TRUE;
    dsState.depthCompareOp = VK_COMPARE_OP_LESS;

    VkPipelineColorBlendAttachmentState cbAtt{};
    cbAtt.blendEnable = VK_TRUE;
    cbAtt.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
    cbAtt.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    cbAtt.colorBlendOp = VK_BLEND_OP_ADD;
    cbAtt.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    cbAtt.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
    cbAtt.alphaBlendOp = VK_BLEND_OP_ADD;
    cbAtt.colorWriteMask = 0xF;
    VkPipelineColorBlendStateCreateInfo cbState{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, nullptr, 0, VK_FALSE, VK_LOGIC_OP_COPY, 1, &cbAtt};
    VkDynamicState dynStates[2]{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynState{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, nullptr, 0, 2, dynStates};

    VkGraphicsPipelineCreateInfo gpInfo{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gpInfo.stageCount = 2; gpInfo.pStages = stages;
    gpInfo.pVertexInputState = &viState; gpInfo.pInputAssemblyState = &iaState;
    gpInfo.pViewportState = &vpState; gpInfo.pRasterizationState = &rsState;
    gpInfo.pMultisampleState = &msState; gpInfo.pDepthStencilState = &dsState;
    gpInfo.pColorBlendState = &cbState; gpInfo.pDynamicState = &dynState;
    gpInfo.layout = pipeLayout; gpInfo.renderPass = renderPass;
    VkPipeline pipeline;
    CHECK_VK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gpInfo, nullptr, &pipeline), "vkCreateGraphicsPipelines");

    VkCommandPoolCreateInfo cpInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, gfxQueueFamily};
    VkCommandPool cmdPool;
    CHECK_VK(vkCreateCommandPool(device, &cpInfo, nullptr, &cmdPool), "vkCreateCommandPool");
    VkCommandBufferAllocateInfo cbAlloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, cmdPool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer cmdBuf;
    CHECK_VK(vkAllocateCommandBuffers(device, &cbAlloc, &cmdBuf), "vkAllocateCommandBuffers");

    bool sessionRunning = false;
    bool wasRightPinched = false;
    StrokeRing activeRing;
    glm::vec3 smoothPinchPos(0.0f);
    glm::vec3 prevStrokePt(0.0f);
    glm::vec3 boxStartPt(0.0f);

    // Start standing cleanly at normal eye height (1.60m) ABOVE the floor grid!
    const float PLAYER_HEIGHT = 1.60f;
    glm::vec3 playerOffset(0.0f, PLAYER_HEIGHT, 0.0f);
    float verticalVelocity = 0.0f;

    // Active Tool Mode: 0 = Tube Sculpt, 1 = Panel Builder, 2 = Grab & Move Panels
    int toolMode = 0;
    int grabbedPanelIdx = -1;
    glm::vec3 grabLocalOffset(0.0f);
    glm::quat grabRotOffset(1.0f, 0.0f, 0.0f, 0.0f);
    bool gravityOn = false;
    int currentWorldSlot = 1;
int spatialOSMode = 0; // 0 = Blank Space Sanctuary, 1 = Inside World (1:1), 2 = Architect God-View (1:40 Diorama)
glm::vec3 savedWorldOffset(0.0f);
    float skyBrightness = 0.85f; // 0.0 = Night Cosmos, 1.0 = Daylight
    glm::vec3 pointLightPos(0.0f, 2.2f, -1.0f);
    glm::vec3 activeColor(0.98f, 0.68f, 0.22f);
    float activeRadius = 0.011f;
    float uiCooldown = 0.0f;

    const glm::vec3 paletteColors[5] = {
        {0.98f, 0.68f, 0.22f}, // Gold
        {0.05f, 0.85f, 1.00f}, // Cyan
        {0.95f, 0.20f, 0.65f}, // Magenta
        {0.15f, 0.95f, 0.45f}, // Emerald
        {0.95f, 0.96f, 0.99f}  // White
    };
    const float brushSizes[3] = { 0.005f, 0.011f, 0.028f };

    auto lastFrameTime = std::chrono::steady_clock::now();
    std::cout << "Ready! You start above the floor. Row 3: [Cyan Cube = Panel] [Yellow = Grab] [Green = Gravity].\n";

    while (g_running) {
        auto now = std::chrono::steady_clock::now();
        float dt = std::min(std::chrono::duration<float>(now - lastFrameTime).count(), 0.05f);
        g_audio.windSpeed.store(0.0f);
        g_audio.sculptEnv.store(0.0f);
        lastFrameTime = now;
        if (uiCooldown > 0.0f) uiCooldown -= dt;

        XrEventDataBuffer event{XR_TYPE_EVENT_DATA_BUFFER};
        while (xrPollEvent(xrInstance, &event) == XR_SUCCESS) {
            if (event.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
                auto* sc = (XrEventDataSessionStateChanged*)&event;
                if (sc->state == XR_SESSION_STATE_READY) {
                    XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO, nullptr, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO};
                    xrBeginSession(session, &bi);
                    sessionRunning = true;
                } else if (sc->state == XR_SESSION_STATE_STOPPING) {
                    xrEndSession(session);
                    sessionRunning = false;
                } else if (sc->state == XR_SESSION_STATE_EXITING || sc->state == XR_SESSION_STATE_LOSS_PENDING) {
                    g_running = false;
                }
            }
            event = {XR_TYPE_EVENT_DATA_BUFFER};
        }

        if (!sessionRunning) continue;

        XrFrameWaitInfo waitInfo{XR_TYPE_FRAME_WAIT_INFO};
        XrFrameState frameState{XR_TYPE_FRAME_STATE};
        xrWaitFrame(session, &waitInfo, &frameState);

        XrFrameBeginInfo beginInfo{XR_TYPE_FRAME_BEGIN_INFO};
        xrBeginFrame(session, &beginInfo);

        XrViewLocateInfo viewLocInfo{XR_TYPE_VIEW_LOCATE_INFO, nullptr, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, frameState.predictedDisplayTime, appSpace};
        XrViewState viewState{XR_TYPE_VIEW_STATE};
        std::vector<XrView> views(viewCount, {XR_TYPE_VIEW});
        xrLocateViews(session, &viewLocInfo, &viewState, viewCount, &viewCount, views.data());

        // True Foot-Level Gravity & Floor/Platform Collision
        float eyeWorldX = views[0].pose.position.x + playerOffset.x;
        float eyeWorldY = views[0].pose.position.y + playerOffset.y;
        float eyeWorldZ = views[0].pose.position.z + playerOffset.z;
        float footWorldY = eyeWorldY - PLAYER_HEIGHT;

        if (gravityOn) {
            verticalVelocity -= 9.8f * dt;
            footWorldY += verticalVelocity * dt;
            playerOffset.y += verticalVelocity * dt;

            float highestFloor = getTerrainHeight(eyeWorldX, eyeWorldZ); // Ground grid is at y = 0.0
            glm::vec3 footPos(eyeWorldX, footWorldY, eyeWorldZ);
            std::vector<PanelObj> allWalkable = panels;
            allWalkable.insert(allWalkable.end(), skyIslandCols.begin(), skyIslandCols.end());
            for (const auto& p : allWalkable) {
                glm::vec3 lf = glm::inverse(p.rot) * (footPos - p.center);
                if (fabs(lf.x) <= p.halfExtents.x + 0.12f && fabs(lf.z) <= p.halfExtents.z + 0.12f) {
                    glm::vec3 wt = p.center + (p.rot * glm::vec3(lf.x, p.halfExtents.y, lf.z));
                    if (wt.y <= footWorldY + 0.35f && wt.y > highestFloor) highestFloor = wt.y;
                }
            }
            if (footWorldY <= highestFloor) {
                if (verticalVelocity < -0.3f) g_audio.thudEnv.store(1.0f);
                float correction = highestFloor - footWorldY;
                playerOffset.y += correction;
                verticalVelocity = 0.0f;
            }
        } else {
            verticalVelocity = 0.0f;
        }

        std::vector<Vertex> dynamicVerts;
        dynamicVerts.reserve(panels.size() * 36 + 3500);

        // Render glowing in-world Point Light Orb
        appendSphere(dynamicVerts, pointLightPos, 0.06f, glm::vec3(1.0f, 0.95f, 0.75f));

        // Render all dynamic movable panels
        for (size_t idx = 0; idx < panels.size(); ++idx) {
            glm::vec3 c = panels[idx].color;
            if ((int)idx == grabbedPanelIdx) c = glm::min(c * 1.35f + glm::vec3(0.15f), glm::vec3(1.0f)); // Highlight when grabbed!
            appendOrientedBox(dynamicVerts, panels[idx].center, panels[idx].halfExtents, panels[idx].rot, c);
        }

        glm::vec3 rightIndexTip(0.0f);
        bool rightHandActive = false;

        XrHandJointLocationEXT handJointsData[2][XR_HAND_JOINT_COUNT_EXT];
        bool handActive[2]{false, false};

        if (pfnLocateHandJoints && handTrackers[0] && handTrackers[1]) {
            for (int h = 0; h < 2; ++h) {
                XrHandJointsLocateInfoEXT locInfo{XR_TYPE_HAND_JOINTS_LOCATE_INFO_EXT, nullptr, appSpace, frameState.predictedDisplayTime};
                XrHandJointLocationsEXT locs{XR_TYPE_HAND_JOINT_LOCATIONS_EXT, nullptr, XR_FALSE, XR_HAND_JOINT_COUNT_EXT, handJointsData[h]};
                if (XR_SUCCEEDED(pfnLocateHandJoints(handTrackers[h], &locInfo, &locs)) && locs.isActive) {
                    handActive[h] = true;
                }
            }
        }

        if (handActive[1]) {
            auto& rTip = handJointsData[1][XR_HAND_JOINT_INDEX_TIP_EXT].pose.position;
            rightIndexTip = glm::vec3(rTip.x, rTip.y, rTip.z) + playerOffset;
            rightHandActive = true;
        }

        // Left Hand: 3-Row Wrist Toolbelt + Flight + Clear
        if (handActive[0]) {
            for (int j = 0; j < 26; ++j) {
                auto& jp = handJointsData[0][j].pose.position;
                glm::vec3 worldJoint = glm::vec3(jp.x, jp.y, jp.z) + playerOffset;
                float r = (j == XR_HAND_JOINT_PALM_EXT) ? 0.016f : 0.0075f;
                appendSphere(dynamicVerts, worldJoint, r, glm::vec3(0.95f, 0.25f, 0.65f));
            }

            auto& wPos = handJointsData[0][XR_HAND_JOINT_WRIST_EXT].pose.position;
            auto& pPos = handJointsData[0][XR_HAND_JOINT_PALM_EXT].pose.position;
            auto& iProx = handJointsData[0][XR_HAND_JOINT_INDEX_PROXIMAL_EXT].pose.position;
            auto& lProx = handJointsData[0][XR_HAND_JOINT_LITTLE_PROXIMAL_EXT].pose.position;

            glm::vec3 wristWorld = glm::vec3(wPos.x, wPos.y, wPos.z) + playerOffset;
            glm::vec3 palmWorld = glm::vec3(pPos.x, pPos.y, pPos.z) + playerOffset;
            glm::vec3 forwardArm = glm::normalize(palmWorld - wristWorld);
            glm::vec3 acrossHand = glm::normalize((glm::vec3(iProx.x, iProx.y, iProx.z) - glm::vec3(lProx.x, lProx.y, lProx.z)));
            glm::vec3 wristUp = glm::normalize(glm::cross(forwardArm, acrossHand));
            if (wristUp.y < 0.0f) wristUp = -wristUp;

            glm::vec3 paletteBase = wristWorld + wristUp * 0.065f - forwardArm * 0.02f;

            // Tap-to-Expand 3D Iconic Wrist Dock + Floating Hover Label
            static bool wristMenuOpen = false;
            glm::vec3 hubPos = paletteBase + wristUp * 0.01f;
            glm::vec3 hubCol = wristMenuOpen ? glm::vec3(0.05f, 0.90f, 1.00f) : glm::vec3(0.35f, 0.75f, 1.00f);
            appendSphere(dynamicVerts, hubPos, wristMenuOpen ? 0.016f : 0.015f, hubCol);
            if (wristMenuOpen) {
                appendSphere(dynamicVerts, hubPos, 0.020f, glm::vec3(0.05f, 0.85f, 1.00f));
            }
            if (rightHandActive && glm::distance(rightIndexTip, hubPos) < 0.028f && uiCooldown <= 0.0f) {
                wristMenuOpen = !wristMenuOpen;
                uiCooldown = 0.42f;
                triggerChime(wristMenuOpen ? 880.0f : 520.0f);
            }

            if (wristMenuOpen) {
                std::string hoveredLabel = "TAP ANY ICON";
                const char* matNames[5] = {"WHITE MAT", "OAK WOOD", "CYAN GLASS", "NEON GLOW", "SLATE STONE"};

                // Row 1 (Closest): 5 Color & Material Spheres
                for (int cIdx = 0; cIdx < 5; ++cIdx) {
                    float offset = (cIdx - 2) * 0.042f;
                    glm::vec3 orbPos = hubPos + wristUp * 0.028f + acrossHand * offset - forwardArm * 0.055f;
                    bool isSelected = (glm::distance(activeColor, paletteColors[cIdx]) < 0.05f);
                    appendSphere(dynamicVerts, orbPos, isSelected ? 0.016f : 0.013f, paletteColors[cIdx]);
                    if (rightHandActive && glm::distance(rightIndexTip, orbPos) < 0.026f) {
                        hoveredLabel = matNames[cIdx];
                        if (!isSelected) {
                            activeColor = paletteColors[cIdx];
                            triggerChime(520.0f + cIdx * 45.0f);
                        }
                    }
                }

                // Row 2 (Middle): 3 Brush Sizes + Tube Brush + Wall Panel + Grab Crosshair + Red Undo Arrow
                const char* sizeNames[3] = {"BRUSH: SMALL", "BRUSH: MED", "BRUSH: LARGE"};
                for (int s = 0; s < 3; ++s) {
                    float offset = -0.105f + s * 0.034f;
                    glm::vec3 sPos = hubPos + wristUp * 0.045f + acrossHand * offset - forwardArm * 0.105f;
                    bool isSelected = (fabs(activeRadius - brushSizes[s]) < 0.001f) && (toolMode == 0);
                    float visualR = 0.008f + s * 0.0038f + (isSelected ? 0.0025f : 0.0f);
                    appendSphere(dynamicVerts, sPos, visualR, isSelected ? activeColor : glm::vec3(0.45f, 0.5f, 0.6f));
                    if (rightHandActive && glm::distance(rightIndexTip, sPos) < 0.024f) {
                        hoveredLabel = sizeNames[s];
                        if (!isSelected) {
                            activeRadius = brushSizes[s];
                            toolMode = 0;
                            triggerChime(680.0f + s * 110.0f);
                        }
                    }
                }

                // Icon: Tube Brush (3D Angled Paintbrush Wand)
                glm::vec3 tubeIconPos = hubPos + wristUp * 0.045f + acrossHand * 0.002f - forwardArm * 0.105f;
                glm::vec3 tubeCol = (toolMode == 0) ? glm::vec3(0.2f, 0.95f, 0.55f) : glm::vec3(0.4f, 0.45f, 0.52f);
                appendOrientedBox(dynamicVerts, tubeIconPos, glm::vec3(0.004f, 0.016f, 0.004f), glm::angleAxis(0.45f, glm::vec3(0,0,1)), tubeCol);
                if (rightHandActive && glm::distance(rightIndexTip, tubeIconPos) < 0.025f) {
                    hoveredLabel = "TUBE BRUSH";
                    if (uiCooldown <= 0.0f && toolMode != 0) { toolMode = 0; uiCooldown = 0.42f; triggerChime(620.0f); }
                }

                // Icon: Wall Panel Builder (Flat 3D Wall Slate)
                glm::vec3 panelBtnPos = hubPos + wristUp * 0.045f + acrossHand * 0.040f - forwardArm * 0.105f;
                glm::vec3 panelCol = (toolMode == 1) ? glm::vec3(0.1f, 0.85f, 1.0f) : glm::vec3(0.35f, 0.4f, 0.5f);
                appendOrientedBox(dynamicVerts, panelBtnPos, glm::vec3(0.015f, 0.011f, 0.003f), glm::quat(1,0,0,0), panelCol);
                if (rightHandActive && glm::distance(rightIndexTip, panelBtnPos) < 0.025f) {
                    hoveredLabel = "WALL PANEL";
                    if (uiCooldown <= 0.0f && toolMode != 1) { toolMode = 1; uiCooldown = 0.42f; triggerChime(650.0f); }
                }

                // Icon: Grab / Move Gizmo (3D Plus Crosshair)
                glm::vec3 grabBtnPos = hubPos + wristUp * 0.045f + acrossHand * 0.078f - forwardArm * 0.105f;
                glm::vec3 grabCol = (toolMode == 2) ? glm::vec3(1.0f, 0.9f, 0.1f) : glm::vec3(0.55f, 0.50f, 0.25f);
                appendOrientedBox(dynamicVerts, grabBtnPos, glm::vec3(0.015f, 0.0035f, 0.0035f), glm::quat(1,0,0,0), grabCol);
                appendOrientedBox(dynamicVerts, grabBtnPos, glm::vec3(0.0035f, 0.015f, 0.0035f), glm::quat(1,0,0,0), grabCol);
                if (rightHandActive && glm::distance(rightIndexTip, grabBtnPos) < 0.025f) {
                    hoveredLabel = "GRAB / MOVE";
                    if (uiCooldown <= 0.0f && toolMode != 2) { toolMode = 2; uiCooldown = 0.42f; triggerChime(600.0f); }
                }

                // Icon: Undo (Red Back-Arrow Bar)
                glm::vec3 undoPos = hubPos + wristUp * 0.045f + acrossHand * 0.116f - forwardArm * 0.105f;
                appendOrientedBox(dynamicVerts, undoPos, glm::vec3(0.014f, 0.005f, 0.005f), glm::quat(1,0,0,0), glm::vec3(1.0f, 0.22f, 0.18f));
                appendOrientedBox(dynamicVerts, undoPos - acrossHand * 0.008f, glm::vec3(0.006f, 0.011f, 0.005f), glm::quat(1,0,0,0), glm::vec3(1.0f, 0.22f, 0.18f));
                if (rightHandActive && glm::distance(rightIndexTip, undoPos) < 0.025f) {
                    hoveredLabel = "UNDO LAST";
                    if (uiCooldown <= 0.0f && !undoHistory.empty()) {
                        UndoEntry last = undoHistory.back();
                        undoHistory.pop_back();
                        tubeVerts.resize(last.tubeVertIdx);
                        panels.resize(last.panelIdx);
                        uiCooldown = 0.42f;
                        triggerChime(440.0f);
                    }
                }

                // Row 3 (Outer): Stacked Blocks for World 1, 2, 3 + Gravity + Lamp + Day/Night
                const char* worldNames[3] = {"WORLD 1", "WORLD 2", "WORLD 3"};
                for (int w = 1; w <= 3; ++w) {
                    float offset = -0.105f + (w - 1) * 0.038f;
                    glm::vec3 wPos = hubPos + wristUp * 0.062f + acrossHand * offset - forwardArm * 0.155f;
                    bool activeW = (currentWorldSlot == w);
                    glm::vec3 wCol = activeW ? glm::vec3(0.2f, 0.85f, 1.0f) : glm::vec3(0.35f, 0.40f, 0.50f);
                    for (int blk = 0; blk < w; ++blk) {
                        appendOrientedBox(dynamicVerts, wPos + wristUp * (blk * 0.006f - 0.004f), glm::vec3(0.011f, 0.0022f, 0.011f), glm::quat(1,0,0,0), wCol);
                    }
                    if (rightHandActive && glm::distance(rightIndexTip, wPos) < 0.025f) {
                        hoveredLabel = worldNames[w - 1];
                        if (uiCooldown <= 0.0f && !activeW) {
                            saveWorldData(tubeVerts, panels, "worlds/world_" + std::to_string(currentWorldSlot) + ".nexus");
                            exportOBJ(tubeVerts, panels, "exports/world_" + std::to_string(currentWorldSlot) + ".obj");
                            currentWorldSlot = w;
                            tubeVerts.clear(); panels.clear(); undoHistory.clear();
                            loadWorldData(tubeVerts, panels, "worlds/world_" + std::to_string(currentWorldSlot) + ".nexus");
                            size_t copyCount = std::min(tubeVerts.size(), MAX_VERTS - 10000);
                            if (copyCount > 0) memcpy(&mappedVerts[staticFloorCount], tubeVerts.data(), copyCount * sizeof(Vertex));
                            uiCooldown = 0.55f;
                            triggerChime(780.0f);
                        }
                    }
                }

                // Icon: Gravity (Tall Green/Red Vertical Drop Pillar)
                glm::vec3 gravBtnPos = hubPos + wristUp * 0.062f + acrossHand * 0.025f - forwardArm * 0.155f;
                glm::vec3 gravCol = gravityOn ? glm::vec3(0.15f, 1.0f, 0.35f) : glm::vec3(0.65f, 0.25f, 0.35f);
                appendOrientedBox(dynamicVerts, gravBtnPos, glm::vec3(0.005f, 0.015f, 0.005f), glm::quat(1,0,0,0), gravCol);
                appendOrientedBox(dynamicVerts, gravBtnPos - wristUp * 0.008f, glm::vec3(0.011f, 0.004f, 0.011f), glm::quat(1,0,0,0), gravCol);
                if (rightHandActive && glm::distance(rightIndexTip, gravBtnPos) < 0.025f) {
                    hoveredLabel = gravityOn ? "GRAVITY: ON" : "GRAVITY: OFF";
                    if (uiCooldown <= 0.0f) {
                        gravityOn = !gravityOn;
                        verticalVelocity = 0.0f;
                        uiCooldown = 0.42f;
                        triggerChime(880.0f);
                    }
                }

                // Icon: Lamp (Warm Glowing Lantern Cube)
                glm::vec3 lampBtnPos = hubPos + wristUp * 0.062f + acrossHand * 0.068f - forwardArm * 0.155f;
                appendOrientedBox(dynamicVerts, lampBtnPos, glm::vec3(0.010f, 0.012f, 0.010f), glm::quat(1,0,0,0), glm::vec3(1.0f, 0.92f, 0.55f));
                if (rightHandActive && glm::distance(rightIndexTip, lampBtnPos) < 0.025f) {
                    hoveredLabel = "MOVE LAMP";
                    if (uiCooldown <= 0.0f) {
                        pointLightPos = rightIndexTip + glm::vec3(0.0f, 0.15f, 0.0f);
                        uiCooldown = 0.42f;
                        triggerChime(950.0f);
                    }
                }

                // Icon: Spawn Bouncy Physics Orb (Glowing Orange Sphere)
                glm::vec3 physBtnPos = hubPos + wristUp * 0.062f + acrossHand * 0.148f - forwardArm * 0.155f;
                appendSphere(dynamicVerts, physBtnPos, 0.013f, glm::vec3(1.0f, 0.48f, 0.08f));
                if (rightHandActive && glm::distance(rightIndexTip, physBtnPos) < 0.025f) {
                    hoveredLabel = "SPAWN ORB";
                    if (uiCooldown <= 0.0f) {
                        glm::vec3 dropPos = hubPos + wristUp * 0.16f - forwardArm * 0.08f;
                        g_physOrbs.push_back({dropPos, glm::vec3(0.0f, 0.6f, 0.0f), activeColor, 0.095f, -1});
                        if (g_physOrbs.size() > 24) g_physOrbs.erase(g_physOrbs.begin());
                        uiCooldown = 0.40f;
                        triggerChime(740.0f);
                    }
                }

                // Icon: Blank Space Sanctuary <-> Dive World Toggle
                glm::vec3 voidBtnPos = hubPos + wristUp * 0.062f + acrossHand * 0.186f - forwardArm * 0.155f;
                glm::vec3 voidCol = (spatialOSMode == 0) ? glm::vec3(0.95f, 0.96f, 1.0f) : glm::vec3(0.35f, 0.45f, 0.65f);
                appendSphere(dynamicVerts, voidBtnPos, 0.015f, voidCol);
                if (rightHandActive && glm::distance(rightIndexTip, voidBtnPos) < 0.025f) {
                    hoveredLabel = (spatialOSMode == 0) ? "DIVE WORLD" : "BLANK SPACE";
                    if (uiCooldown <= 0.0f) {
                        if (spatialOSMode != 0) {
                            savedWorldOffset = playerOffset;
                            playerOffset = glm::vec3(0.0f);
                            gravityOn = false;
                            spatialOSMode = 0;
                        } else {
                            playerOffset = savedWorldOffset;
                            spatialOSMode = 1;
                        }
                        uiCooldown = 0.45f;
                        triggerChime(spatialOSMode == 0 ? 520.0f : 920.0f);
                    }
                }

                // Icon: 1:40 Miniature Architect God-View Toggle
                glm::vec3 archBtnPos = hubPos + wristUp * 0.062f + acrossHand * 0.224f - forwardArm * 0.155f;
                glm::vec3 archCol = (spatialOSMode == 2) ? glm::vec3(1.0f, 0.78f, 0.15f) : glm::vec3(0.45f, 0.40f, 0.30f);
                appendOrientedBox(dynamicVerts, archBtnPos, glm::vec3(0.013f, 0.005f, 0.013f), glm::quat(1,0,0,0), archCol);
                if (rightHandActive && glm::distance(rightIndexTip, archBtnPos) < 0.025f) {
                    hoveredLabel = (spatialOSMode == 2) ? "1:1 SCALE" : "GOD VIEW";
                    if (uiCooldown <= 0.0f) {
                        if (spatialOSMode != 2) {
                            savedWorldOffset = playerOffset;
                            gravityOn = false;
                            spatialOSMode = 2;
                        } else {
                            playerOffset = savedWorldOffset;
                            spatialOSMode = 1;
                        }
                        uiCooldown = 0.45f;
                        triggerChime(840.0f);
                    }
                }

                // Icon: Day / Night Sky (Golden Sun / Indigo Diamond)
                glm::vec3 skyBtnPos = hubPos + wristUp * 0.062f + acrossHand * 0.110f - forwardArm * 0.155f;
                bool isDay = (skyBrightness > 0.5f);
                appendOrientedBox(dynamicVerts, skyBtnPos, glm::vec3(0.010f), glm::angleAxis(0.78f, glm::vec3(0,0,1)), isDay ? glm::vec3(1.0f, 0.85f, 0.25f) : glm::vec3(0.25f, 0.20f, 0.55f));
                if (rightHandActive && glm::distance(rightIndexTip, skyBtnPos) < 0.025f) {
                    hoveredLabel = isDay ? "SKY: DAY" : "SKY: NIGHT";
                    if (uiCooldown <= 0.0f) {
                        skyBrightness = isDay ? 0.0f : 0.85f;
                        uiCooldown = 0.42f;
                        triggerChime(820.0f);
                    }
                }

                // Floating 3D Text Header right above the menu showing the exact hovered tool name!
                glm::vec3 labelOrigin = hubPos + wristUp * 0.105f - forwardArm * 0.115f;
                appendText3D(dynamicVerts, hoveredLabel, labelOrigin, acrossHand, wristUp, 0.0024f, glm::vec3(0.05f, 0.95f, 1.0f));
            }

                                    auto& thumb = handJointsData[0][XR_HAND_JOINT_THUMB_TIP_EXT].pose.position;
            auto& index = handJointsData[0][XR_HAND_JOINT_INDEX_TIP_EXT].pose.position;
            auto& indexBase = handJointsData[0][XR_HAND_JOINT_INDEX_PROXIMAL_EXT].pose.position;
            auto& pinky = handJointsData[0][XR_HAND_JOINT_LITTLE_TIP_EXT].pose.position;

            glm::vec3 pThumb = glm::vec3(thumb.x, thumb.y, thumb.z) + playerOffset;
            glm::vec3 pIndex = glm::vec3(index.x, index.y, index.z) + playerOffset;
            glm::vec3 pIndexBase = glm::vec3(indexBase.x, indexBase.y, indexBase.z) + playerOffset;
            glm::vec3 pPinky = glm::vec3(pinky.x, pinky.y, pinky.z) + playerOffset;
            auto& rOri = handJointsData[1][XR_HAND_JOINT_PALM_EXT].pose.orientation;
            glm::quat handRot(rOri.w, rOri.x, rOri.y, rOri.z);

            float pinchDist = glm::distance(pThumb, pIndex);
            float indexOpen = glm::distance(pIndex, palmWorld);
            float pinkyOpen = glm::distance(pPinky, palmWorld);

            bool pinched = (pinchDist < 0.020f) && (pinkyOpen > 0.065f);
            bool pointing = (indexOpen > 0.085f) && (pinkyOpen < 0.055f) && (pinchDist > 0.035f);

            if (pinched && uiCooldown <= 0.0f) {
                if (grabbedPanelIdx >= 0 && grabbedPanelIdx < (int)panels.size()) {
                    undoHistory.push_back({tubeVerts.size(), panels.size()});
                    panels.push_back(panels[grabbedPanelIdx]);
                    grabbedPanelIdx = (int)panels.size() - 1;
                    uiCooldown = 0.45f; triggerChime(660.0f);
                } else if (!tubeVerts.empty() || !panels.empty()) {
                    tubeVerts.clear(); panels.clear(); undoHistory.clear(); uiCooldown = 0.45f; triggerChime(660.0f);
                }
            } else if (pointing) {
                glm::vec3 flyDir = glm::normalize(pIndex - pIndexBase);
                if (gravityOn) flyDir.y = 0.0f;
                if (glm::length(flyDir) > 0.01f) {
                    playerOffset += glm::normalize(flyDir) * (2.5f * dt);
                    g_audio.windSpeed.store(1.0f);
                    float minFlightY = getTerrainHeight(views[0].pose.position.x + playerOffset.x, views[0].pose.position.z + playerOffset.z) + 0.3f;
                    if (playerOffset.y < minFlightY) playerOffset.y = minFlightY;
                }
            }
        }

        // Right Hand: Mode 0 = Tube Sculpt | Mode 1 = Panel Drag | Mode 2 = Grab & Move Panels
        if (handActive[1]) {
            for (int j = 0; j < 26; ++j) {
                auto& jp = handJointsData[1][j].pose.position;
                glm::vec3 worldJoint = glm::vec3(jp.x, jp.y, jp.z) + playerOffset;
                float r = (j == XR_HAND_JOINT_PALM_EXT) ? 0.016f : 0.0075f;
                appendSphere(dynamicVerts, worldJoint, r, activeColor);
            }

            auto& thumb = handJointsData[1][XR_HAND_JOINT_THUMB_TIP_EXT].pose.position;
            auto& index = handJointsData[1][XR_HAND_JOINT_INDEX_TIP_EXT].pose.position;
            auto& palm  = handJointsData[1][XR_HAND_JOINT_PALM_EXT].pose.position;
            auto& rOri  = handJointsData[1][XR_HAND_JOINT_PALM_EXT].pose.orientation;
            auto& pinky = handJointsData[1][XR_HAND_JOINT_LITTLE_TIP_EXT].pose.position;

            glm::vec3 pThumb = glm::vec3(thumb.x, thumb.y, thumb.z) + playerOffset;
            glm::vec3 pIndex = glm::vec3(index.x, index.y, index.z) + playerOffset;
            glm::vec3 pPalm  = glm::vec3(palm.x, palm.y, palm.z) + playerOffset;
            glm::vec3 pPinky = glm::vec3(pinky.x, pinky.y, pinky.z) + playerOffset;
            glm::quat handRot(rOri.w, rOri.x, rOri.y, rOri.z);

            glm::vec3 mid = (pThumb + pIndex) * 0.5f;
            float pinchDist = glm::distance(pThumb, pIndex);
            float pinkyOpen = glm::distance(pPinky, pPalm);
            bool pinched = (pinchDist < 0.020f) && (pinkyOpen > 0.065f);

            if (toolMode == 0) {
                grabbedPanelIdx = -1;
                if (pinched) {
                    if (!wasRightPinched) {
                        smoothPinchPos = mid;
                        prevStrokePt = mid;
                        activeRing.valid = false;
                        wasRightPinched = true;
                        undoHistory.push_back({tubeVerts.size(), panels.size()});
                    } else {
                        smoothPinchPos = glm::mix(smoothPinchPos, mid, 0.45f);
                        if (glm::distance(smoothPinchPos, prevStrokePt) > 0.005f && (tubeVerts.size() + 200 < MAX_VERTS - 20000)) {
                            size_t oldSize = tubeVerts.size();
                            appendWeldedSegment(tubeVerts, activeRing, prevStrokePt, smoothPinchPos, activeRadius, activeColor);
                            size_t added = tubeVerts.size() - oldSize;
                            memcpy(&mappedVerts[staticFloorCount + oldSize], &tubeVerts[oldSize], added * sizeof(Vertex));
                            prevStrokePt = smoothPinchPos;
                        }
                    }
                } else {
                    wasRightPinched = false;
                    activeRing.valid = false;
                }
            } else if (toolMode == 1) {
                grabbedPanelIdx = -1;
                if (pinched) {
                    if (!wasRightPinched) {
                        boxStartPt = mid;
                        smoothPinchPos = mid;
                        wasRightPinched = true;
                    } else {
                        smoothPinchPos = glm::mix(smoothPinchPos, mid, 0.5f);
                        glm::vec3 bMin = glm::min(boxStartPt, smoothPinchPos) - glm::vec3(activeRadius);
                        glm::vec3 bMax = glm::max(boxStartPt, smoothPinchPos) + glm::vec3(activeRadius);
                        appendBox(dynamicVerts, bMin, bMax, activeColor * 0.85f);
                    }
                } else if (wasRightPinched) {
                    glm::vec3 bMin = glm::min(boxStartPt, smoothPinchPos) - glm::vec3(activeRadius);
                    glm::vec3 bMax = glm::max(boxStartPt, smoothPinchPos) + glm::vec3(activeRadius);
                    if (glm::distance(bMin, bMax) > 0.03f) {
                        undoHistory.push_back({tubeVerts.size(), panels.size()});
                        panels.push_back({(bMin + bMax) * 0.5f, (bMax - bMin) * 0.5f, glm::quat(1,0,0,0), activeColor});
                    }
                    wasRightPinched = false;
                }
            } else if (toolMode == 2) {
                // Grab & Move Panels Mode
                if (pinched) {
                    if (!wasRightPinched) {
                        wasRightPinched = true;
                        grabbedPanelIdx = -1;
                        for (int idx = (int)panels.size() - 1; idx >= 0; --idx) {
                            if (distanceToOBB(mid, panels[idx]) < 0.08f) {
                                grabbedPanelIdx = idx;
                                glm::quat invH = glm::inverse(handRot);
                                grabLocalOffset = invH * (panels[idx].center - mid);
                                grabRotOffset = invH * panels[idx].rot;
                                break;
                            }
                        }
                    } else if (grabbedPanelIdx >= 0 && grabbedPanelIdx < (int)panels.size()) {
                        panels[grabbedPanelIdx].rot = handRot * grabRotOffset;
                        panels[grabbedPanelIdx].center = mid + (handRot * grabLocalOffset);
                    }
                } else {
                    wasRightPinched = false;
                    grabbedPanelIdx = -1;
                }
            }
        }

        if (wasRightPinched) g_audio.sculptEnv.store(1.0f);
        // Simulate & Render Interactive Two-Hand Physics Orbs
        glm::vec3 lPalmPos = handActive[0] ? (glm::vec3(handJointsData[0][XR_HAND_JOINT_PALM_EXT].pose.position.x, handJointsData[0][XR_HAND_JOINT_PALM_EXT].pose.position.y, handJointsData[0][XR_HAND_JOINT_PALM_EXT].pose.position.z) + playerOffset) : glm::vec3(0.0f);
        glm::vec3 rPalmPos = rightHandActive ? (glm::vec3(handJointsData[1][XR_HAND_JOINT_PALM_EXT].pose.position.x, handJointsData[1][XR_HAND_JOINT_PALM_EXT].pose.position.y, handJointsData[1][XR_HAND_JOINT_PALM_EXT].pose.position.z) + playerOffset) : glm::vec3(0.0f);
        glm::vec3 lPalmVel = (dt > 0.0001f && handActive[0])  ? (lPalmPos - prevLeftPalm) / dt : glm::vec3(0.0f);
        glm::vec3 rPalmVel = (dt > 0.0001f && rightHandActive) ? (rPalmPos - prevRightPalm) / dt : glm::vec3(0.0f);
        prevLeftPalm = lPalmPos;
        prevRightPalm = rPalmPos;

        bool lPinchNow = handActive[0] && (glm::distance(glm::vec3(handJointsData[0][XR_HAND_JOINT_THUMB_TIP_EXT].pose.position.x, handJointsData[0][XR_HAND_JOINT_THUMB_TIP_EXT].pose.position.y, handJointsData[0][XR_HAND_JOINT_THUMB_TIP_EXT].pose.position.z),
                                                          glm::vec3(handJointsData[0][XR_HAND_JOINT_INDEX_TIP_EXT].pose.position.x, handJointsData[0][XR_HAND_JOINT_INDEX_TIP_EXT].pose.position.y, handJointsData[0][XR_HAND_JOINT_INDEX_TIP_EXT].pose.position.z)) < 0.032f);
        bool rPinchNow = rightHandActive && (glm::distance(glm::vec3(handJointsData[1][XR_HAND_JOINT_THUMB_TIP_EXT].pose.position.x, handJointsData[1][XR_HAND_JOINT_THUMB_TIP_EXT].pose.position.y, handJointsData[1][XR_HAND_JOINT_THUMB_TIP_EXT].pose.position.z),
                                                           glm::vec3(handJointsData[1][XR_HAND_JOINT_INDEX_TIP_EXT].pose.position.x, handJointsData[1][XR_HAND_JOINT_INDEX_TIP_EXT].pose.position.y, handJointsData[1][XR_HAND_JOINT_INDEX_TIP_EXT].pose.position.z)) < 0.032f);

        for (auto& orb : g_physOrbs) {
            if (orb.heldByHand == 0) {
                if (lPinchNow && handActive[0]) { orb.pos = lPalmPos; orb.vel = lPalmVel; }
                else { orb.heldByHand = -1; orb.vel *= 1.25f; triggerChime(660.0f); }
            } else if (orb.heldByHand == 1) {
                if (rPinchNow && rightHandActive) { orb.pos = rPalmPos; orb.vel = rPalmVel; }
                else { orb.heldByHand = -1; orb.vel *= 1.25f; triggerChime(660.0f); }
            } else {
                if (lPinchNow && handActive[0] && glm::distance(lPalmPos, orb.pos) < orb.radius + 0.08f) orb.heldByHand = 0;
                else if (rPinchNow && rightHandActive && glm::distance(rPalmPos, orb.pos) < orb.radius + 0.08f) orb.heldByHand = 1;
            }

            if (orb.heldByHand == -1) {
                orb.vel.y -= 9.81f * dt;
                orb.vel *= std::max(0.0f, 1.0f - 0.18f * dt);
                orb.pos += orb.vel * dt;

                if (handActive[0] && glm::distance(lPalmPos, orb.pos) < orb.radius + 0.065f) {
                    glm::vec3 pushDir = glm::normalize(orb.pos - lPalmPos + glm::vec3(0, 0.01f, 0));
                    orb.pos = lPalmPos + pushDir * (orb.radius + 0.068f);
                    orb.vel = lPalmVel * 1.35f + pushDir * 2.2f;
                    triggerChime(580.0f);
                }
                if (rightHandActive && glm::distance(rPalmPos, orb.pos) < orb.radius + 0.065f) {
                    glm::vec3 pushDir = glm::normalize(orb.pos - rPalmPos + glm::vec3(0, 0.01f, 0));
                    orb.pos = rPalmPos + pushDir * (orb.radius + 0.068f);
                    orb.vel = rPalmVel * 1.35f + pushDir * 2.2f;
                    triggerChime(620.0f);
                }

                float groundY = getTerrainHeight(orb.pos.x, orb.pos.z) + orb.radius;
                if (orb.pos.y < groundY) {
                    orb.pos.y = groundY;
                    glm::vec3 n = getTerrainNormal(orb.pos.x, orb.pos.z);
                    if (groundY - orb.radius <= -0.35f) {
                        orb.vel.y = std::abs(orb.vel.y) * 0.25f + 0.35f;
                        orb.vel.x *= 0.92f; orb.vel.z *= 0.92f;
                    } else if (glm::dot(orb.vel, n) < 0.0f) {
                        orb.vel = glm::reflect(orb.vel, n) * 0.72f;
                        if (glm::length(orb.vel) > 1.2f) triggerChime(320.0f + std::min(glm::length(orb.vel) * 40.0f, 400.0f));
                    }
                }

                std::vector<PanelObj> colliders = panels;
                colliders.insert(colliders.end(), skyIslandCols.begin(), skyIslandCols.end());
                for (const auto& p : colliders) {
                    glm::vec3 localP = glm::inverse(p.rot) * (orb.pos - p.center);
                    glm::vec3 clamped = glm::clamp(localP, -p.halfExtents, p.halfExtents);
                    glm::vec3 diff = localP - clamped;
                    float distSq = glm::dot(diff, diff);
                    if (distSq < orb.radius * orb.radius) {
                        float d = sqrtf(std::max(distSq, 1e-6f));
                        glm::vec3 localN = (distSq > 1e-6f) ? (diff / d) : glm::vec3(0, 1, 0);
                        glm::vec3 worldN = p.rot * localN;
                        orb.pos += worldN * (orb.radius - d + 0.002f);
                        if (glm::dot(orb.vel, worldN) < 0.0f) {
                            orb.vel = glm::reflect(orb.vel, worldN) * 0.78f;
                            if (glm::length(orb.vel) > 1.0f) triggerChime(460.0f);
                        }
                    }
                }
            }

            appendSphere(dynamicVerts, orb.pos, orb.radius, orb.color);
        }

        if (spatialOSMode == 0) {
            const char* gateNames[3] = {"GATE 1: MEADOW", "GATE 2: REALM 2", "GATE 3: REALM 3"};
            for (int g = 1; g <= 3; ++g) {
                glm::vec3 gatePos((g - 2) * 1.15f, 1.35f, -1.85f);
                bool isCur = (currentWorldSlot == g);
                glm::vec3 frameCol = isCur ? glm::vec3(0.05f, 0.90f, 1.00f) : glm::vec3(0.45f, 0.55f, 0.75f);
                appendOrientedBox(dynamicVerts, gatePos + glm::vec3(-0.36f, 0.0f, 0.0f), glm::vec3(0.035f, 0.55f, 0.035f), glm::quat(1,0,0,0), frameCol);
                appendOrientedBox(dynamicVerts, gatePos + glm::vec3( 0.36f, 0.0f, 0.0f), glm::vec3(0.035f, 0.55f, 0.035f), glm::quat(1,0,0,0), frameCol);
                appendOrientedBox(dynamicVerts, gatePos + glm::vec3( 0.00f, 0.55f, 0.0f), glm::vec3(0.40f, 0.035f, 0.035f), glm::quat(1,0,0,0), frameCol);
                appendText3D(dynamicVerts, gateNames[g - 1], gatePos + glm::vec3(0.0f, 0.72f, 0.0f), glm::vec3(1,0,0), glm::vec3(0,1,0), 0.0065f, frameCol);

                if ((rightHandActive && glm::distance(rightIndexTip, gatePos) < 0.45f && uiCooldown <= 0.0f) ||
                    (glm::distance(glm::vec3(views[0].pose.position.x, views[0].pose.position.y, views[0].pose.position.z) + playerOffset, gatePos) < 0.55f && uiCooldown <= 0.0f)) {
                    if (currentWorldSlot != g) {
                        currentWorldSlot = g;
                        tubeVerts.clear(); panels.clear(); undoHistory.clear();
                        loadWorldData(tubeVerts, panels, "worlds/world_" + std::to_string(currentWorldSlot) + ".nexus");
                        size_t copyCount = std::min(tubeVerts.size(), MAX_VERTS - 10000);
                        if (copyCount > 0) memcpy(&mappedVerts[staticFloorCount], tubeVerts.data(), copyCount * sizeof(Vertex));
                    }
                    playerOffset = savedWorldOffset;
                    spatialOSMode = 1;
                    uiCooldown = 0.65f;
                    triggerChime(960.0f);
                }
            }
        }

        size_t dynOffset = staticFloorCount + tubeVerts.size();
        if (!dynamicVerts.empty() && dynOffset + dynamicVerts.size() < MAX_VERTS) {
            memcpy(&mappedVerts[dynOffset], dynamicVerts.data(), dynamicVerts.size() * sizeof(Vertex));
        }
        uint32_t totalDrawVerts = (uint32_t)(dynOffset + dynamicVerts.size());

        std::vector<XrCompositionLayerProjectionView> projViews(viewCount, {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW});

        vkResetCommandBuffer(cmdBuf, 0);
        VkCommandBufferBeginInfo cmdBegin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        vkBeginCommandBuffer(cmdBuf, &cmdBegin);

        for (uint32_t i = 0; i < viewCount; ++i) {
            uint32_t imgIdx = 0;
            XrSwapchainImageAcquireInfo acqInfo{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
            xrAcquireSwapchainImage(swapchains[i].handle, &acqInfo, &imgIdx);
            XrSwapchainImageWaitInfo waitImg{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO, nullptr, XR_INFINITE_DURATION};
            xrWaitSwapchainImage(swapchains[i].handle, &waitImg);

            glm::vec3 pos = glm::vec3(views[i].pose.position.x, views[i].pose.position.y, views[i].pose.position.z) + playerOffset;
            glm::quat rot(views[i].pose.orientation.w, views[i].pose.orientation.x, views[i].pose.orientation.y, views[i].pose.orientation.z);
            glm::mat4 viewMat = glm::inverse(glm::translate(glm::mat4(1.0f), pos) * glm::mat4_cast(rot));
            glm::mat4 projMat = createProjection(views[i].fov, 0.05f, 500.0f);

            PushConstants pc{};
            pc.viewProj = projMat * viewMat;
            pc.eyePos = glm::vec4(pos, (spatialOSMode == 0) ? 1.0f : skyBrightness);
            float tSec = std::chrono::duration<float>(now.time_since_epoch()).count();
            pc.pointLight = glm::vec4(pointLightPos, fmod(tSec, 100.0f));

            VkClearValue clears[2]{};
            glm::vec3 cSky = glm::mix(glm::vec3(0.008f, 0.014f, 0.032f), glm::vec3(0.18f, 0.34f, 0.58f), skyBrightness);
            clears[0].color = {{cSky.r, cSky.g, cSky.b, 1.0f}};
            clears[1].depthStencil = {1.0f, 0};

            VkRenderPassBeginInfo rpBegin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
            rpBegin.renderPass = renderPass;
            rpBegin.framebuffer = swapchains[i].framebuffers[imgIdx];
            rpBegin.renderArea = {{0, 0}, {swapchains[i].width, swapchains[i].height}};
            rpBegin.clearValueCount = 2;
            rpBegin.pClearValues = clears;

            vkCmdBeginRenderPass(cmdBuf, &rpBegin, VK_SUBPASS_CONTENTS_INLINE);
            vkCmdBindPipeline(cmdBuf, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
            vkCmdPushConstants(cmdBuf, pipeLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(PushConstants), &pc);

            VkDeviceSize offsets[1]{0};
            vkCmdBindVertexBuffers(cmdBuf, 0, 1, &vtxBuffer, offsets);

            VkViewport vp{0, 0, (float)swapchains[i].width, (float)swapchains[i].height, 0.0f, 1.0f};
            VkRect2D scissor{{0, 0}, {swapchains[i].width, swapchains[i].height}};
            vkCmdSetViewport(cmdBuf, 0, 1, &vp);
            vkCmdSetScissor(cmdBuf, 0, 1, &scissor);

            if (spatialOSMode == 0) {
                    uint32_t dynCount = static_cast<uint32_t>(totalDrawVerts - dynOffset);
                    if (dynCount > 0) vkCmdDraw(cmdBuf, dynCount, 1, static_cast<uint32_t>(dynOffset), 0);
                } else {
                    if (spatialOSMode == 2) {
                        glm::mat4 miniScale = glm::translate(glm::mat4(1.0f), glm::vec3(0.0f, 0.85f, -1.10f))
                                            * glm::scale(glm::mat4(1.0f), glm::vec3(0.025f));
                        PushConstants godPC = pc;
                        godPC.viewProj = pc.viewProj * miniScale;
                        vkCmdPushConstants(cmdBuf, pipeLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(PushConstants), &godPC);
                    }
                    vkCmdDraw(cmdBuf, totalDrawVerts, 1, 0, 0);
                }
            vkCmdEndRenderPass(cmdBuf);

            XrSwapchainImageReleaseInfo relInfo{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
            xrReleaseSwapchainImage(swapchains[i].handle, &relInfo);

            projViews[i].pose = views[i].pose;
            projViews[i].fov = views[i].fov;
            projViews[i].subImage = {swapchains[i].handle, {{0, 0}, {(int32_t)swapchains[i].width, (int32_t)swapchains[i].height}}, 0};
        }

        vkEndCommandBuffer(cmdBuf);
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cmdBuf;
        vkQueueSubmit(gfxQueue, 1, &submit, VK_NULL_HANDLE);
        vkQueueWaitIdle(gfxQueue);

        XrCompositionLayerProjection layer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        layer.space = appSpace;
        layer.viewCount = viewCount;
        layer.views = projViews.data();
        const XrCompositionLayerBaseHeader* layers[] = {(XrCompositionLayerBaseHeader*)&layer};

        XrFrameEndInfo endInfo{XR_TYPE_FRAME_END_INFO};
        endInfo.displayTime = frameState.predictedDisplayTime;
        endInfo.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        endInfo.layerCount = frameState.shouldRender ? 1 : 0;
        endInfo.layers = layers;
        xrEndFrame(session, &endInfo);
    }

    saveWorldData(tubeVerts, panels, "worlds/world_" + std::to_string(currentWorldSlot) + ".nexus");
                    exportOBJ(tubeVerts, panels, "exports/world_" + std::to_string(currentWorldSlot) + ".obj");
    if (audioReady) ma_device_uninit(&audioDev);
    xrDestroySession(session);
    xrDestroyInstance(xrInstance);
    return 0;
}
