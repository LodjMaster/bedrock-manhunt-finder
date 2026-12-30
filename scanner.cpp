#include <iostream>
#include <fstream>
#include <vector>
#include <string>
#include <cmath>
#include <cstdint>
#include <atomic>
#include <thread>
#include <mutex>
#include <chrono>
#include <algorithm>
#include <random>
#include <iomanip>

extern "C" {
#include "generator.h"
#include "biomenoise.h"
#include "finders.h"
}

using namespace std;

struct SeedCandidate {
    int64_t seed;
    int score;
    int max_y;
    int min_y;
    int relief;
    bool priority_match;
    string primary_biome;
    vector<string> tags;
    vector<string> structures;
    string radar_height;
    string radar_biome;
};

struct StructHit {
    bool found = false;
    int block_x = 0;
    int block_z = 0;
    bool variant_flag = false;
};

// Exact Bedrock Edition 32-bit MT19937 regional structure placement + biome viability check
static inline StructHit check_bedrock_mt_structure(const Generator* g, int64_t seed, int spacing, int separation, uint32_t salt, int max_block_radius, int cubiomes_biome_check) {
    StructHit hit;
    uint32_t range = (uint32_t)(spacing - separation);
    for (int rx = -1; rx <= 0; ++rx) {
        for (int rz = -1; rz <= 0; ++rz) {
            uint64_t s = (uint64_t)seed + (uint64_t)(int64_t)rx * 341873128712ULL + (uint64_t)(int64_t)rz * 132897987541ULL + (uint64_t)salt;
            mt19937 rng((uint32_t)(s & 0xFFFFFFFFULL));
            uint32_t r1 = rng();
            uint32_t r2 = rng();
            int cx = rx * spacing + (int)(r1 % range);
            int cz = rz * spacing + (int)(r2 % range);
            int bx = cx * 16 + 8;
            int bz = cz * 16 + 8;
            if (abs(bx) <= max_block_radius && abs(bz) <= max_block_radius) {
                if (cubiomes_biome_check >= 0 && !isViableStructurePos(cubiomes_biome_check, (Generator*)g, bx, bz, 0)) {
                    continue;
                }
                if (hit.found) {
                    hit.variant_flag = true;
                } else {
                    hit.found = true;
                    hit.block_x = bx;
                    hit.block_z = bz;
                    hit.variant_flag = (rng() % 100) < 28;
                }
            }
        }
    }
    return hit;
}

// Java/Bedrock shared parity structures (Ruined Portal & 37x37 Abandoned Camp / Trail Ruins grid)
static inline StructHit check_parity_structure(const Generator* g, int struct_type, uint64_t seed, int max_block_radius) {
    StructHit hit;
    for (int rx = -1; rx <= 0; ++rx) {
        for (int rz = -1; rz <= 0; ++rz) {
            Pos p;
            if (!getStructurePos(struct_type, MC_1_21_3, seed, rx, rz, &p)) continue;
            if (abs(p.x) <= max_block_radius && abs(p.z) <= max_block_radius) {
                if (!isViableStructurePos(struct_type, (Generator*)g, p.x, p.z, 0)) continue;
                if (hit.found) {
                    hit.variant_flag = true;
                } else {
                    hit.found = true;
                    hit.block_x = p.x;
                    hit.block_z = p.z;
                    hit.variant_flag = (((seed ^ (uint64_t)p.x * 31ULL ^ (uint64_t)p.z * 17ULL) >> 8) % 100) < 28;
                }
            }
        }
    }
    return hit;
}

static inline uint8_t map_biome_code(int id, int y) {
    if (y <= -15) return 6; // True Surface Sinkhole (Y <= -15)
    if (id == ocean || id == deep_ocean || id == warm_ocean || id == lukewarm_ocean || id == cold_ocean || id == frozen_ocean || id == river) return 7;
    if (id == pale_garden) return 2;
    if (id == cherry_grove) return 3;
    if (id == jagged_peaks || id == frozen_peaks || id == stony_peaks) return 4;
    if (id == desert || id == badlands || id == eroded_badlands || id == wooded_badlands) return 5;
    if (id == birch_forest || id == old_growth_birch_forest || id == flower_forest || id == dark_forest) return 1;
    if (id == meadow || id == grove || id == snowy_slopes || id == windswept_hills || id == windswept_gravelly_hills) return 8;
    return 0;
}

static inline const char* biome_label(int code) {
    switch (code) {
        case 1: return "Birch / Dark Forest";
        case 2: return "Pale Garden";
        case 3: return "Cherry Grove";
        case 4: return "Jagged Peaks";
        case 5: return "Badlands / Desert";
        case 6: return "Exposed Deep Sinkhole";
        case 7: return "Ocean / Coast";
        case 8: return "Windswept / Meadow";
        default: return "Plains / Forest";
    }
}

static inline bool evaluate_seed(Generator* g, int32_t seed32, const string& priority_filter, SeedCandidate& out) {
    int64_t seed = (int64_t)seed32;

    // Stage 1: Single-point 6D climate noise check at spawn (0, 64, 0)
    applySeed(g, DIM_OVERWORLD, (uint64_t)seed);
    int64_t np[6];
    int center_id = sampleBiomeNoise(&g->bn, np, 0, 16, 0, NULL, SAMPLE_NO_DEPTH);
    int64_t cont = np[2];
    int64_t eros = np[3];
    int64_t weird_abs = abs(np[4]);

    bool extreme_climate = (weird_abs > 6800) || (eros < -4800 && cont > 2200) || (eros > 5500);
    bool rare_spawn_biome = (center_id == pale_garden || center_id == cherry_grove || center_id == jagged_peaks || center_id == eroded_badlands);

    if (!extreme_climate && !rare_spawn_biome) {
        return false;
    }

    // Stage 2: SurfaceNoise + 5x5 coarse height probe
    SurfaceNoise sn;
    initSurfaceNoise(&sn, DIM_OVERWORLD, (uint64_t)seed);

    int coarse_max = -64, coarse_min = 320;
    for (int gz = 0; gz < 5; ++gz) {
        for (int gx = 0; gx < 5; ++gx) {
            float y_val = 0.0f;
            int id = 0;
            mapApproxHeight(&y_val, &id, g, &sn, -16 + gx * 8, -16 + gz * 8, 1, 1);
            int yi = (int)y_val;
            if (yi > coarse_max) coarse_max = yi;
            if (yi < coarse_min) coarse_min = yi;
        }
    }

    if (coarse_max < 145 && coarse_min > -14 && !rare_spawn_biome) {
        return false;
    }

    // Stage 3: Full 32x32 Spawn Radar Scan (-256 to +256)
    float heights[1024];
    int ids[1024];
    mapApproxHeight(heights, ids, g, &sn, -16, -16, 32, 32);

    int max_y = -64, min_y = 320;
    int counts[9] = {0};
    int steep_chunks = 0;
    int cave_chunks = 0;
    string radar_h, radar_b;
    radar_h.reserve(1024);
    radar_b.reserve(1024);

    const char* b62 = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    const char* hex = "0123456789ABCDEF";

    for (int gz = 0; gz < 32; ++gz) {
        for (int gx = 0; gx < 32; ++gx) {
            int idx = gz * 32 + gx;
            int y = clamp((int)heights[idx], -60, 310);
            if (y > max_y) max_y = y;
            if (y < min_y) min_y = y;

            uint8_t bcode = map_biome_code(ids[idx], y);
            counts[bcode]++;
            if (y <= -15) cave_chunks++;

            if (gx > 0 && abs((int)heights[idx] - (int)heights[idx - 1]) >= 28) {
                steep_chunks++;
            }

            int norm_y = clamp((y + 64) * 61 / 320, 0, 61);
            radar_h.push_back(b62[norm_y]);
            radar_b.push_back(hex[bcode]);
        }
    }

    // Stage 4: Bedrock MT19937 & Shared Parity Spawn Structures (-256..+256)
    StructHit village  = check_bedrock_mt_structure(g, seed, 34, 8,  10387312U,  256, Village);
    StructHit outpost  = check_bedrock_mt_structure(g, seed, 32, 8,  165745296U, 256, Outpost);
    StructHit mansion  = check_bedrock_mt_structure(g, seed, 80, 20, 10387319U,  288, Mansion);
    StructHit portal   = check_parity_structure(g, Ruined_Portal, (uint64_t)seed, 256);
    StructHit camp     = check_parity_structure(g, Trail_Ruins,   (uint64_t)seed, 256);

    int relief = max_y - min_y;
    int score = 0;
    vector<string> tags;
    vector<string> structs;

    if (max_y >= 245) { score += 100; tags.push_back("Y=250+ Sky Obelisk"); }
    else if (max_y >= 215) { score += 75; tags.push_back("Y=220+ Spire"); }
    else if (max_y >= 180) { score += 55; tags.push_back("Y=180+ Peak"); }
    else if (max_y >= 150) { score += 35; tags.push_back("Y=150+ High Terrain"); }

    if (relief >= 180) { score += 55; tags.push_back("Amplified-Style Relief"); }
    if (steep_chunks >= 24) { score += 45; tags.push_back("Swiss-Cheese / Sheer Cliffs"); }

    if (min_y <= -20 && cave_chunks >= 8) {
        score += 75;
        tags.push_back("Exposed Deep Sinkhole (Y<=-20)");
    } else if (min_y <= -15 && cave_chunks >= 3) {
        score += 45;
        tags.push_back("Deep Spawn Sinkhole");
    }

    int best_b = 0;
    for (int i = 1; i < 9; ++i) {
        if (counts[i] > counts[best_b]) best_b = i;
    }

    if (counts[1] >= 180) {
        score += 35;
        tags.push_back("Huge Birch / Dark Forest");
        if (max_y >= 150) { score += 50; tags.push_back("High-Altitude Forest (Y=150+)"); }
    }
    if (counts[2] >= 160) {
        score += 50;
        tags.push_back("Massive Pale Garden");
        if (max_y >= 175) { score += 65; tags.push_back("Sky Pale Garden (Y=180+)"); }
    }
    if (counts[3] >= 140) {
        score += 40;
        tags.push_back("Large Cherry Grove");
        if (max_y >= 150) { score += 50; tags.push_back("High-Altitude Cherry Grove (Y=150+)"); }
    }
    if (counts[5] >= 200 && max_y >= 210) {
        score += 65;
        tags.push_back("Badlands / Desert Obelisk (Y=220+)");
    }
    if (counts[7] >= 140) {
        tags.push_back("Ocean Near Spawn");
    }

    auto get_y_at = [&](int bx, int bz) -> int {
        int gx = clamp((bx + 256) / 16, 0, 31);
        int gz = clamp((bz + 256) / 16, 0, 31);
        return (int)heights[gz * 32 + gx];
    };

    if (camp.found) {
        score += 30;
        structs.push_back("Abandoned Camp (" + to_string(camp.block_x) + "," + to_string(camp.block_z) + ")");
        tags.push_back("Abandoned Camp at Spawn");
        if (camp.variant_flag) { score += 20; tags.push_back("Camp Buried Copper Chest"); }
    }
    if (village.found) {
        score += 25;
        int vy = get_y_at(village.block_x, village.block_z);
        structs.push_back("Village (" + to_string(village.block_x) + "," + to_string(village.block_z) + " Y~" + to_string(vy) + ")");
        tags.push_back("Spawn Village");
        if (vy <= -15) { score += 65; tags.push_back("Sinkhole Bottom Village"); }
        else if (vy >= 140) { score += 45; tags.push_back("High-Altitude Village"); }
    }
    if (portal.found) {
        score += 20;
        structs.push_back("Ruined Portal (" + to_string(portal.block_x) + "," + to_string(portal.block_z) + ")");
        tags.push_back("Spawn Ruined Portal");
    }
    if (outpost.found) {
        int oy = get_y_at(outpost.block_x, outpost.block_z);
        score += 25;
        structs.push_back("Pillager Outpost (" + to_string(outpost.block_x) + "," + to_string(outpost.block_z) + " Y~" + to_string(oy) + ")");
        if (oy >= 140) { score += 55; tags.push_back("High-Altitude Pillager Outpost"); }
    }
    if (mansion.found) {
        score += 65;
        structs.push_back("Woodland Mansion (" + to_string(mansion.block_x) + "," + to_string(mansion.block_z) + ")");
        tags.push_back("Spawn Woodland Mansion");
        if (mansion.variant_flag) { score += 75; tags.push_back("Double Woodland Mansion"); }
    }
    if (score < 110) return false;
        bool priority = false;
    if (!priority_filter.empty() && priority_filter != "AFK") {
        for (const auto& t : tags) {
            if (t.find(priority_filter) != string::npos) {
                priority = true;
                break;
            }
        }
    }

    out.seed = seed;
    out.score = score;
    out.max_y = max_y;
    out.min_y = min_y;
    out.relief = relief;
    out.priority_match = priority;
    out.primary_biome = biome_label(best_b);
    out.tags = move(tags);
    out.structures = move(structs);
    out.radar_height = move(radar_h);
    out.radar_biome = move(radar_b);
    return true;
}

int main(int argc, char** argv) {
    int duration_seconds = (argc > 1) ? stoi(argv[1]) : 900;
    string priority_filter = (argc > 2) ? argv[2] : "AFK";
    int max_keep = (argc > 3) ? stoi(argv[3]) : 350;

    unsigned int num_threads = max(1u, thread::hardware_concurrency());
    cout << "Starting Turbo Cubiomes MCBE 26.70+ Scanner on " << num_threads << " threads for " << duration_seconds << "s...\n";

    atomic<uint64_t> total_checked{0};
    atomic<bool> stop_flag{false};
    mutex results_mtx;
    vector<SeedCandidate> found;

    auto start_time = chrono::steady_clock::now();

    vector<thread> workers;
    for (unsigned int t = 0; t < num_threads; ++t) {
        workers.emplace_back([&, t]() {
            Generator g;
            setupGenerator(&g, MC_1_21_3, 0);

            random_device rd;
            uint64_t rng_state = ((uint64_t)rd() << 32) ^ (uint64_t)chrono::high_resolution_clock::now().time_since_epoch().count() ^ (t * 0x9E3779B97F4A7C15ULL);
            uint64_t local_count = 0;

            while (!stop_flag.load(memory_order_relaxed)) {
                rng_state = (rng_state ^ (rng_state >> 30)) * 0xbf58476d1ce4e5b9ULL + 0x9E3779B97F4A7C15ULL;
                int32_t candidate_seed = (int32_t)(rng_state & 0xFFFFFFFFULL);

                SeedCandidate res;
                if (evaluate_seed(&g, candidate_seed, priority_filter, res)) {
                    lock_guard<mutex> lock(results_mtx);
                    found.push_back(move(res));
                }

                if (++local_count >= 50000) {
                    total_checked.fetch_add(local_count, memory_order_relaxed);
                    local_count = 0;
                    auto elapsed = chrono::duration_cast<chrono::seconds>(chrono::steady_clock::now() - start_time).count();
                    if (elapsed >= duration_seconds) {
                        stop_flag.store(true, memory_order_relaxed);
                    }
                }
            }
            total_checked.fetch_add(local_count, memory_order_relaxed);
        });
    }

    for (auto& w : workers) w.join();

    auto elapsed_ms = chrono::duration_cast<chrono::milliseconds>(chrono::steady_clock::now() - start_time).count();
    double secs = max(0.001, elapsed_ms / 1000.0);
    uint64_t checked = total_checked.load();
    double rate = checked / secs;

    sort(found.begin(), found.end(), [](const SeedCandidate& a, const SeedCandidate& b) {
        if (a.priority_match != b.priority_match) return a.priority_match > b.priority_match;
        return a.score > b.score;
    });
    if ((int)found.size() > max_keep) {
        found.resize(max_keep);
    }

    cout << "Checked " << checked << " real seeds in " << fixed << setprecision(1) << secs
         << "s (" << (uint64_t)rate << " seeds/sec). Saved " << found.size() << " winners.\n";

    ofstream out_file("batch_results.json");
    char q = '"';
    out_file << "{\n";
    out_file << "  " << q << "stats" << q << ": {\n";
    out_file << "    " << q << "checked" << q << ": " << checked << ",\n";
    out_file << "    " << q << "seconds" << q << ": " << fixed << setprecision(2) << secs << ",\n";
    out_file << "    " << q << "seeds_per_sec" << q << ": " << (uint64_t)rate << "\n";
    out_file << "  },\n";
    out_file << "  " << q << "seeds" << q << ": [\n";
    for (size_t i = 0; i < found.size(); ++i) {
        const auto& s = found[i];
        out_file << "    {\n";
        out_file << "      " << q << "seed" << q << ": " << q << s.seed << q << ",\n";
        out_file << "      " << q << "score" << q << ": " << s.score << ",\n";
        out_file << "      " << q << "priority" << q << ": " << (s.priority_match ? "true" : "false") << ",\n";
        out_file << "      " << q << "max_y" << q << ": " << s.max_y << ",\n";
        out_file << "      " << q << "min_y" << q << ": " << s.min_y << ",\n";
        out_file << "      " << q << "relief" << q << ": " << s.relief << ",\n";
        out_file << "      " << q << "primary_biome" << q << ": " << q << s.primary_biome << q << ",\n";
        out_file << "      " << q << "tags" << q << ": [";
        for (size_t j = 0; j < s.tags.size(); ++j) {
            out_file << q << s.tags[j] << q << (j + 1 < s.tags.size() ? ", " : "");
        }
        out_file << "],\n";
        out_file << "      " << q << "structures" << q << ": [";
        for (size_t j = 0; j < s.structures.size(); ++j) {
            out_file << q << s.structures[j] << q << (j + 1 < s.structures.size() ? ", " : "");
        }
        out_file << "],\n";
        out_file << "      " << q << "radar_height" << q << ": " << q << s.radar_height << q << ",\n";
        out_file << "      " << q << "radar_biome" << q << ": " << q << s.radar_biome << q << "\n";
        out_file << "    }" << (i + 1 < found.size() ? "," : "") << "\n";
    }
    out_file << "  ]\n}\n";
    return 0;
}
