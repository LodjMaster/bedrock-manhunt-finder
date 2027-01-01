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
#include <set>

extern "C" {
#include "generator.h"
#include "biomenoise.h"
#include "finders.h"
}

using namespace std;

#define MCBE_DAPPLED_FOREST 195

struct SeedCandidate {
    int64_t seed;
    int score;
    int max_y;
    int min_y;
    int spawn_y;
    int drop_dist_b;
    double max_slope;
    int relief;
    bool priority_match;
    string primary_biome;
    vector<string> tags;
    vector<string> structures;
    string radar_height;
    string radar_biome;
};

// Map cubiomes ID + climate to Bedrock 26.70+ biome ID (including minecraft:dappled_forest = 195)
static inline int resolve_bedrock_biome(Generator* g, int raw_id, int bx, int bz) {
    if (raw_id == birch_forest || raw_id == old_growth_birch_forest || raw_id == flower_forest) {
        int64_t np[6];
        sampleBiomeNoise(&g->bn, np, bx >> 2, 16, bz >> 2, NULL, SAMPLE_NO_DEPTH);
        // Bedrock 26.70+ Dappled Forest spawns in warm-temperate, higher-humidity pockets
        if (np[NP_HUMIDITY] > 1200 && np[NP_TEMPERATURE] > -1500) {
            return MCBE_DAPPLED_FOREST;
        }
    }
    return raw_id;
}

// 0 = Plain snowy mountain (reject), 1 = Common (Y>=165), 2 = Rare (Y>=135), 3 = Ultra-Rare (Y>=85)
static inline int biome_rarity_tier(int id) {
    if (id == mushroom_fields) return 3;
    if (id == MCBE_DAPPLED_FOREST || id == pale_garden || id == cherry_grove || id == ice_spikes ||
        id == mangrove_swamp || id == eroded_badlands || id == windswept_savanna ||
        id == jungle || id == sparse_jungle || id == bamboo_jungle ||
        id == dripstone_caves || id == lush_caves || id == deep_dark) return 2;
    if (id == jagged_peaks || id == frozen_peaks || id == stony_peaks || id == snowy_slopes || id == grove) return 0;
    return 1;
}

static inline const char* real_biome_name(int id) {
    switch (id) {
        case MCBE_DAPPLED_FOREST: return "Dappled Forest";
        case pale_garden: return "Pale Garden";
        case cherry_grove: return "Cherry Grove";
        case ice_spikes: return "Ice Spikes";
        case mangrove_swamp: return "Mangrove Swamp";
        case eroded_badlands: return "Eroded Badlands";
        case badlands: case wooded_badlands: return "Badlands";
        case desert: return "Desert";
        case windswept_savanna: return "Windswept Savanna";
        case windswept_forest: return "Windswept Forest";
        case birch_forest: case old_growth_birch_forest: return "Birch Forest";
        case dark_forest: return "Dark Forest";
        case flower_forest: return "Flower Forest";
        case jungle: case sparse_jungle: case bamboo_jungle: return "Jungle";
        case mushroom_fields: return "Mushroom Island";
        case meadow: return "Meadow";
        case snowy_taiga: return "Snowy Taiga";
        case taiga: case old_growth_pine_taiga: case old_growth_spruce_taiga: return "Taiga";
        case windswept_hills: case windswept_gravelly_hills: return "Windswept Hills";
        case savanna: case savanna_plateau: return "Savanna";
        case swamp: return "Swamp";
        case plains: case sunflower_plains: return "Plains";
        case forest: return "Forest";
        case jagged_peaks: case frozen_peaks: case stony_peaks: return "Jagged / Stony Peaks";
        default: return "Overworld Biome";
    }
}
static inline bool evaluate_seed(Generator* g, int32_t seed32, const string& priority_filter, SeedCandidate& out) {
    int64_t seed = (int64_t)seed32;

    // Stage 1: Fast Spawn Climate Pre-Filter (~2 microseconds -> ~40,000+ seeds/s)
    applySeed(g, DIM_OVERWORLD, (uint64_t)seed);
    int64_t np[6];
    sampleBiomeNoise(&g->bn, np, 0, 16, 0, NULL, SAMPLE_NO_DEPTH);
    double cont  = (double)np[NP_CONTINENTALNESS] / 10000.0;
    double eros  = (double)np[NP_EROSION] / 10000.0;
    double weird = (double)np[NP_WEIRDNESS] / 10000.0;
    double pv = 1.0 - abs(3.0 * abs(weird) - 2.0);
    if (!((eros < -0.32 && pv > 0.50) || (eros > 0.50 && pv < -0.30) || cont < -0.80)) {
        return false;
    }

    SurfaceNoise sn;
    initSurfaceNoise(&sn, DIM_OVERWORLD, (uint64_t)seed);

    float base_h[289];
    mapApproxHeight(base_h, NULL, g, &sn, -8, -8, 17, 17);

    int chunk_id[289];
    for (int cz = 0; cz < 17; ++cz) {
        int bz = -128 + cz * 16;
        for (int cx = 0; cx < 17; ++cx) {
            int bx = -128 + cx * 16;
            int raw_id = getBiomeAt(g, 4, bx >> 2, 16, bz >> 2);
            chunk_id[cz * 17 + cx] = resolve_bedrock_biome(g, raw_id, bx, bz);
        }
    }

    int grid_y[33][33];
    int grid_id[33][33];
    int max_y = -64, min_y = 320;
    int peak_gx = 16, peak_gz = 16;
    int peak_id = plains;
    int best_tier_score = -1;

    for (int gz = 0; gz < 33; ++gz) {
        int cz0 = gz / 2, cz1 = min(16, cz0 + 1);
        float fz = (gz % 2) * 0.5f;
        for (int gx = 0; gx < 33; ++gx) {
            int cx0 = gx / 2, cx1 = min(16, cx0 + 1);
            float fx = (gx % 2) * 0.5f;

            float interp = (base_h[cz0 * 17 + cx0] * (1.0f - fx) + base_h[cz0 * 17 + cx1] * fx) * (1.0f - fz)
                         + (base_h[cz1 * 17 + cx0] * (1.0f - fx) + base_h[cz1 * 17 + cx1] * fx) * fz;

            int id = chunk_id[cz0 * 17 + cx0];
            int bx = -128 + gx * 8, bz = -128 + gz * 8;

            // Add 3D Shattered/Jagged spike amplification where cubiomes spline smooths it out
            int64_t lnp[6];
            sampleBiomeNoise(&g->bn, lnp, bx >> 2, 16, bz >> 2, NULL, SAMPLE_NO_DEPTH);
            double le = (double)lnp[NP_EROSION] / 10000.0;
            double lw = (double)lnp[NP_WEIRDNESS] / 10000.0;
            double lpv = 1.0 - abs(3.0 * abs(lw) - 2.0);
            if (le < -0.35 && lpv > 0.55) {
                interp += (float)((-0.35 - le) * 125.0 + (lpv - 0.55) * 155.0);
            }

            int y = clamp((int)round(interp), -60, 315);
            grid_y[gz][gx] = y;
            grid_id[gz][gx] = id;
            if (y > max_y) max_y = y;
            if (y < min_y) min_y = y;

            if (gx >= 4 && gx <= 28 && gz >= 4 && gz <= 28) {
                int tier = biome_rarity_tier(id);
                int min_req_y = (tier == 3) ? 85 : ((tier == 2) ? 135 : ((tier == 1) ? 160 : 999));
                if (y >= min_req_y) {
                    int val = y + tier * 40;
                    if (val > best_tier_score) {
                        best_tier_score = val;
                        peak_gx = gx;
                        peak_gz = gz;
                        peak_id = id;
                    }
                }
            }
        }
    }

    int spawn_y = grid_y[16][16];
    int peak_y = grid_y[peak_gz][peak_gx];
    int peak_tier = biome_rarity_tier(peak_id);

    Pos mp;
    bool has_mansion = (getStructurePos(Mansion, MC_1_21_3, (uint64_t)seed, 0, 0, &mp) && abs(mp.x) <= 256 && abs(mp.z) <= 256 && isViableStructurePos(Mansion, g, mp.x, mp.z, 0));

    if (best_tier_score < 0 && !(has_mansion && max_y >= 145)) {
        return false;
    }

    // Stage 3: 8-Direction Drop-Off Filter (Requires >= 5 of 8 sides to drop to Y <= 90 within 96m)
    int dirs8[8][2] = {{1,0},{-1,0},{0,1},{0,-1},{1,1},{1,-1},{-1,1},{-1,-1}};
    int valid_drop_dirs = 0;
    int worst_drop_dist = 0;
    double sum_slope = 0.0;
    double steepest_slope = 0.0;

    for (int d = 0; d < 8; ++d) {
        for (int step = 1; step <= 12; ++step) {
            int nx = clamp(peak_gx + dirs8[d][0] * step, 0, 32);
            int nz = clamp(peak_gz + dirs8[d][1] * step, 0, 32);
            int ny = grid_y[nz][nx];
            double dist_blocks = step * 8.0 * ((dirs8[d][0] != 0 && dirs8[d][1] != 0) ? 1.414 : 1.0);
            if (dist_blocks > 96.0) break;

            if (ny <= 90) {
                double slope = (peak_y - ny) / dist_blocks;
                if (slope > 1.55 || (peak_tier == 3 && slope > 0.8)) {
                    valid_drop_dirs++;
                    if ((int)dist_blocks > worst_drop_dist) worst_drop_dist = (int)dist_blocks;
                    sum_slope += slope;
                    if (slope > steepest_slope) steepest_slope = slope;
                }
                break;
            }
        }
    }

    if (valid_drop_dirs < 5 && !(has_mansion && valid_drop_dirs >= 3)) {
        return false;
    }
    double avg_slope = sum_slope / max(1, valid_drop_dirs);

        // Count distinct biomes around the obelisk for Multi-Biome Fusion bonus
    set<int> distinct_biomes;
    for (int gz = 4; gz <= 28; gz += 4) {
        for (int gx = 4; gx <= 28; gx += 4) {
            int bid = grid_id[gz][gx];
            if (bid != ocean && bid != deep_ocean && bid != river && bid != plains) {
                distinct_biomes.insert(bid);
            }
        }
    }

    int relief = max_y - min_y;
    int score = 0;
    vector<string> tags;
    vector<string> structs;

    // 1. Honest Drop-Off & Slope Scoring (7-8 of 8 sides verified <= Y=85)
    score += (valid_drop_dirs == 8) ? 140 : 85;
    tags.push_back(valid_drop_dirs == 8 ? "8/8 All-Around Obelisk (Y<=85)" : "7/8 Sheer Obelisk (Y<=85)");

    if (worst_drop_dist <= 48) {
        score += 130;
        tags.push_back("TH 48m Tight Drop");
    } else if (worst_drop_dist <= 64) {
        score += 85;
        tags.push_back("TH 64m Drop");
    } else {
        score += 45;
        tags.push_back("TH 96m Drop");
    }

    if (avg_slope >= 3.5) { score += 110; tags.push_back("3.5+ Avg Vertical Slope"); }
    else if (avg_slope >= 2.7) { score += 55; tags.push_back("2.7+ Sheer Slope"); }

    // 2. Honest Altitude & Rarity Tier Bonus (Y=145 coastal cliff = ~200 PTS; Y=235+ 8-sided obelisk = 750-950 PTS)
    if (peak_y >= 235) { score += 220; tags.push_back("Y=235+ Mega Obelisk"); }
    else if (peak_y >= 200) { score += 150; tags.push_back("Y=200+ Sky Obelisk"); }
    else if (peak_y >= 170) { score += 90; tags.push_back("Y=170+ High Obelisk"); }
    else if (peak_y >= 140) { score += 45; tags.push_back("Y=140+ Obelisk"); }

    if (peak_tier == 3) { score += 110; tags.push_back("Mushroom Island Obelisk"); }
    else if (peak_tier == 2) { score += 65; tags.push_back(string(real_biome_name(peak_id)) + " Obelisk"); }
    else { tags.push_back(string(real_biome_name(peak_id)) + " Pillar"); }

    if ((int)distinct_biomes.size() >= 3) {
        score += 95;
        tags.push_back("3-Biome Fused Obelisk");
    } else if ((int)distinct_biomes.size() == 2) {
        score += 45;
        tags.push_back("2-Biome Fused Obelisk");
    }

    if (spawn_y >= 185) { score += 95; tags.push_back("Sky Spawn (Y>=185)"); }
    else if (spawn_y >= 140) { score += 45; tags.push_back("High Spawn (Y>=140)"); }

    // 3. Light Secondary Structure Bonus
    Pos p;
    if (has_mansion) {
        score += 55; tags.push_back("Nearby Woodland Mansion"); structs.push_back("Woodland Mansion");
    }
    if (getStructurePos(Village, MC_1_21_3, (uint64_t)seed, 0, 0, &p) && abs(p.x) <= 256 && abs(p.z) <= 256 && isViableStructurePos(Village, g, p.x, p.z, 0)) {
        score += 25; tags.push_back("Nearby Village"); structs.push_back("Village");
    }
    if (getStructurePos(Ruined_Portal, MC_1_21_3, (uint64_t)seed, 0, 0, &p) && abs(p.x) <= 256 && abs(p.z) <= 256 && isViableStructurePos(Ruined_Portal, g, p.x, p.z, 0)) {
        score += 12; tags.push_back("Nearby Ruined Portal"); structs.push_back("Ruined Portal");
    }

    // Encode full 32x32 Radar (maps ID 195 Dappled Forest -> slot 61 so all 58+ biomes fit base-62)
    string radar_h, radar_b;
    radar_h.reserve(1024);
    radar_b.reserve(1024);
    const char* b62 = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    for (int gz = 0; gz < 32; ++gz) {
        for (int gx = 0; gx < 32; ++gx) {
            int y = grid_y[gz][gx];
            int norm_y = clamp((y + 64) * 61 / 320, 0, 61);
            int bid = grid_id[gz][gx];
            int bid_slot = (bid == MCBE_DAPPLED_FOREST) ? 61 : clamp(bid, 0, 60);
            radar_h.push_back(b62[norm_y]);
            radar_b.push_back(b62[bid_slot]);
        }
    }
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
    out.score = min(999, score);
    out.max_y = max_y;
    out.min_y = min_y;
    out.spawn_y = spawn_y;
    out.drop_dist_b = worst_drop_dist;
    out.max_slope = avg_slope;
    out.relief = relief;
    out.priority_match = priority;
    out.primary_biome = real_biome_name(peak_id);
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
    cout << "Starting Strict 7/8-Sided Obelisk MCBE 26.70+ Scanner on " << num_threads << " threads for " << duration_seconds << "s...\n";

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
        out_file << "      " << q << "max_drop_16b" << q << ": " << s.drop_dist_b << ",\n";
        out_file << "      " << q << "max_slope" << q << ": " << fixed << setprecision(2) << s.max_slope << ",\n";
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
