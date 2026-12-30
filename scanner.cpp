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
    int spawn_y;
    int max_drop_16b;
    int pillar_sides;
    int relief;
    bool priority_match;
    string primary_biome;
    vector<string> tags;
    vector<string> structures;
    string radar_height;
    string radar_biome;
};

static inline uint8_t map_biome_code(int id, int y) {
    if (y <= -15) return 6;
    if (id == ocean || id == deep_ocean || id == warm_ocean || id == lukewarm_ocean || id == cold_ocean || id == frozen_ocean || id == river) return 7;
    if (id == pale_garden) return 2;
    if (id == cherry_grove) return 3;
    if (id == ice_spikes) return 9;
    if (id == jagged_peaks || id == frozen_peaks || id == stony_peaks) return 4;
    if (id == desert || id == badlands || id == eroded_badlands || id == wooded_badlands) return 5;
    if (id == birch_forest || id == old_growth_birch_forest || id == flower_forest || id == dark_forest) return 1;
    if (id == jungle || id == sparse_jungle || id == bamboo_jungle) return 10;
    if (id == mushroom_fields) return 11;
    if (id == meadow || id == grove || id == snowy_slopes || id == windswept_hills || id == windswept_gravelly_hills) return 8;
    return 0;
}

static inline const char* biome_label(int code) {
    switch (code) {
        case 1: return "Temperate / Dappled Forest Band";
        case 2: return "Pale Garden";
        case 3: return "Cherry Grove";
        case 4: return "Jagged / Stony Peaks";
        case 5: return "Desert / Badlands";
        case 6: return "Exposed Crater Sinkhole";
        case 7: return "Ocean / Coast";
        case 8: return "Windswept / Meadow";
        case 9: return "Ice Spikes";
        case 10: return "Jungle";
        case 11: return "Mushroom Island";
        default: return "Plains / Forest";
    }
}

static inline bool evaluate_seed(Generator* g, int32_t seed32, const string& priority_filter, SeedCandidate& out) {
    int64_t seed = (int64_t)seed32;

    // Stage 1: Ultra-Fast Weirdness + Erosion Noise Check at Spawn (0, 0)
    // Computes only 2 noise parameters instead of full 6D biome climate (~1 microsecond)
    setBiomeSeed(&g->bn, (uint64_t)seed, 0);
    double weird = sampleDoublePerlin(&g->bn.climate[NP_WEIRDNESS], 0, 0, 0);
    double eros  = sampleDoublePerlin(&g->bn.climate[NP_EROSION], 0, 0, 0);

    // Isolated sky pillars & mega-craters require strong Peaks/Valleys folding + low/high erosion
    double pv = 1.0 - abs(3.0 * abs(weird) - 2.0);
    if (pv < 0.62 && eros > -0.45 && eros < 0.55) {
        return false;
    }

    // Stage 2: SurfaceNoise + 5x5 Coarse Height Probe across -256..+256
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

    if (coarse_max < 155 && coarse_min > -16) {
        return false;
    }

    // Stage 3: Full 32x32 Spawn Radar Scan (-256 to +256 at 16-block chunk resolution)
    float heights[1024];
    int ids[1024];
    mapApproxHeight(heights, ids, g, &sn, -16, -16, 32, 32);

    int max_y = -64, min_y = 320;
    int peak_gx = 16, peak_gz = 16;
    int spawn_y = (int)heights[16 * 32 + 16];
    int counts[12] = {0};
    int steep_chunks = 0;
    int max_drop_16b = 0;
    int cave_chunks = 0;
    string radar_h, radar_b;
    radar_h.reserve(1024);
    radar_b.reserve(1024);

    const char* b62 = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    const char* hex = "0123456789ABCDEF";

    for (int gz = 0; gz < 32; ++gz) {
        for (int gx = 0; gx < 32; ++gx) {
            int idx = gz * 32 + gx;
            int y = clamp((int)heights[idx], -60, 315);
            if (y > max_y) {
                max_y = y;
                peak_gx = gx;
                peak_gz = gz;
            }
            if (y < min_y) min_y = y;

            uint8_t bcode = map_biome_code(ids[idx], y);
            counts[bcode]++;
            if (y <= -15) cave_chunks++;

            int local_drop = 0;
            if (gx > 0)  local_drop = max(local_drop, y - (int)heights[idx - 1]);
            if (gx < 31) local_drop = max(local_drop, y - (int)heights[idx + 1]);
            if (gz > 0)  local_drop = max(local_drop, y - (int)heights[idx - 32]);
            if (gz < 31) local_drop = max(local_drop, y - (int)heights[idx + 32]);
            if (local_drop > max_drop_16b) max_drop_16b = local_drop;
            if (local_drop >= 35) steep_chunks++;

            int norm_y = clamp((y + 64) * 61 / 320, 0, 61);
            radar_h.push_back(b62[norm_y]);
            radar_b.push_back(hex[bcode]);
        }
    }
        // 360-Degree Isolated Pillar / Sheer Wall Check (TH 48b-96b -> Y<=95 on N, S, E, W)
    auto get_h = [&](int gx, int gz) -> int {
        gx = clamp(gx, 0, 31);
        gz = clamp(gz, 0, 31);
        return (int)heights[gz * 32 + gx];
    };

    int pillar_sides = 0;
    int tight_pillar_sides = 0;
    int dirs[4][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};
    for (int d = 0; d < 4; ++d) {
        int h48 = get_h(peak_gx + dirs[d][0] * 3, peak_gz + dirs[d][1] * 3); // 48 blocks out
        int h64 = get_h(peak_gx + dirs[d][0] * 4, peak_gz + dirs[d][1] * 4); // 64 blocks out
        int h96 = get_h(peak_gx + dirs[d][0] * 6, peak_gz + dirs[d][1] * 6); // 96 blocks out
        if (max_y >= 165 && (h48 <= 95 || h64 <= 95)) {
            tight_pillar_sides++;
            pillar_sides++;
        } else if (max_y >= 165 && h96 <= 95) {
            pillar_sides++;
        }
    }

    int relief = max_y - min_y;
    int score = 0;
    vector<string> tags;
    vector<string> structs;

    // 1. 4-Sided Isolated Sky Pillar & Sheer Wall Scoring
    if (tight_pillar_sides == 4) {
        score += 420;
        tags.push_back("4-Sided Sky Pillar (TH 48-64b)");
    } else if (pillar_sides == 4) {
        score += 340;
        tags.push_back("4-Sided Isolated Pillar (TH 96b)");
    } else if (pillar_sides == 3) {
        score += 230;
        tags.push_back("3-Sided Sheer Cliff Wall");
    } else if (pillar_sides == 2) {
        score += 110;
        tags.push_back("2-Sided Sheer Ridge");
    }

    if (max_drop_16b >= 85) { score += 160; tags.push_back("85b+ Sheer 16m Drop"); }
    else if (max_drop_16b >= 60) { score += 105; tags.push_back("60b+ Sheer 16m Drop"); }

    if (steep_chunks >= 32) { score += 95; tags.push_back("Amplified Swiss-Cheese Cliffs"); }

    // 2. Extreme Altitude (Gradual slopes with <2 sheer sides get heavily reduced)
    bool has_pillar_or_wall = (pillar_sides >= 2 || max_drop_16b >= 60);
    if (max_y >= 245) {
        score += has_pillar_or_wall ? 160 : 30;
        tags.push_back(has_pillar_or_wall ? "Y=250+ Sky Obelisk" : "Y=250+ Gradual Mountain");
    } else if (max_y >= 215) {
        score += has_pillar_or_wall ? 120 : 25;
        tags.push_back(has_pillar_or_wall ? "Y=220+ Sheer Spire" : "Y=220+ Peak");
    } else if (max_y >= 185) {
        score += has_pillar_or_wall ? 85 : 15;
        tags.push_back("Y=185+ High Terrain");
    } else if (max_y >= 160) {
        score += has_pillar_or_wall ? 45 : 10;
        tags.push_back("Y=160+ Elevated");
    }

    if (spawn_y >= 190) { score += 130; tags.push_back("Sky Spawn (Y>=190)"); }
    else if (spawn_y >= 145) { score += 65; tags.push_back("High Spawn (Y>=145)"); }

    // 3. Massive Exposed Crater Sinkholes
    if (min_y <= -20 && cave_chunks >= 25) {
        score += 210;
        tags.push_back("Mega Crater Sinkhole (Y<=-20)");
    } else if (min_y <= -18 && cave_chunks >= 10) {
        score += 125;
        tags.push_back("Exposed Deep Sinkhole (Y<=-18)");
    }
        // 4. Rare Biomes + Unusual Altitude Combos
    int best_b = 0;
    for (int i = 1; i < 12; ++i) {
        if (counts[i] > counts[best_b]) best_b = i;
    }

    if (counts[9] >= 40) {
        score += 105;
        tags.push_back("Ice Spikes at Spawn");
        if (max_y >= 200) { score += 170; tags.push_back("Sky Ice Spikes (Y=200+)"); }
        else if (max_y >= 170) { score += 95; tags.push_back("High-Altitude Ice Spikes (Y=170+)"); }
    }
    if (counts[2] >= 120) {
        score += 105;
        tags.push_back("Pale Garden at Spawn");
        if (max_y >= 150) { score += 130; tags.push_back("High-Altitude Pale Garden (Y=150+)"); }
    }
    if (counts[3] >= 100) {
        score += 95;
        tags.push_back("Cherry Grove at Spawn");
        if (max_y >= 155) { score += 120; tags.push_back("High-Altitude Cherry Grove (Y=155+)"); }
    }
    if (counts[1] >= 160 && max_y >= 165) {
        score += 125;
        tags.push_back("High-Altitude Dappled / Temperate Forest (Y=165+)");
        if (max_y >= 215) { score += 120; tags.push_back("Extreme Sky Forest (Y=215+)"); }
    }
    if (counts[5] >= 160 && max_y >= 205) {
        score += 155;
        tags.push_back("Desert / Badlands Spire (Y=205+)");
    }
    if (counts[10] >= 140 && max_y >= 165) {
        score += 100;
        tags.push_back("High-Altitude Jungle (Y=165+)");
    }
    if (counts[11] >= 60) {
        if (has_pillar_or_wall || max_y >= 150) {
            score += 140;
            tags.push_back("Extreme Mushroom Island");
        } else {
            score += 20;
            tags.push_back("Mushroom Island");
        }
    }

    // 5. Light Secondary Structure Bonus
    Pos p;
    if (getStructurePos(Mansion, MC_1_21_3, (uint64_t)seed, 0, 0, &p) && abs(p.x) <= 288 && abs(p.z) <= 288 && isViableStructurePos(Mansion, g, p.x, p.z, 0)) {
        score += 55;
        tags.push_back("Nearby Woodland Mansion");
        structs.push_back("Woodland Mansion");
    }
    if (getStructurePos(Village, MC_1_21_3, (uint64_t)seed, 0, 0, &p) && abs(p.x) <= 256 && abs(p.z) <= 256 && isViableStructurePos(Village, g, p.x, p.z, 0)) {
        score += 30;
        tags.push_back("Nearby Village");
        structs.push_back("Village");
    }
    if (getStructurePos(Ruined_Portal, MC_1_21_3, (uint64_t)seed, 0, 0, &p) && abs(p.x) <= 256 && abs(p.z) <= 256 && isViableStructurePos(Ruined_Portal, g, p.x, p.z, 0)) {
        score += 15;
        tags.push_back("Nearby Ruined Portal");
        structs.push_back("Ruined Portal");
    }

    if (score < 175) return false;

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
    out.spawn_y = spawn_y;
    out.max_drop_16b = max_drop_16b;
    out.pillar_sides = pillar_sides;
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
    int max_keep = (argc > 3) ? stoi(argv[3]) : 400;

    unsigned int num_threads = max(1u, thread::hardware_concurrency());
    cout << "Starting 360-Pillar MCBE 26.70+ Scanner on " << num_threads << " threads for " << duration_seconds << "s...\n";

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
        out_file << "      " << q << "raw_score" << q << ": " << s.score << ",\n";
        out_file << "      " << q << "score" << q << ": " << s.score << ",\n";
        out_file << "      " << q << "priority" << q << ": " << (s.priority_match ? "true" : "false") << ",\n";
        out_file << "      " << q << "max_y" << q << ": " << s.max_y << ",\n";
        out_file << "      " << q << "min_y" << q << ": " << s.min_y << ",\n";
        out_file << "      " << q << "spawn_y" << q << ": " << s.spawn_y << ",\n";
        out_file << "      " << q << "max_drop_16b" << q << ": " << s.max_drop_16b << ",\n";
        out_file << "      " << q << "pillar_sides" << q << ": " << s.pillar_sides << ",\n";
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
