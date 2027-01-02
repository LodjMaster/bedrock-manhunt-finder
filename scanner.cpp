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

#define MCBE_DAPPLED_FOREST 195

struct SeedCandidate {
    int64_t seed;
    int score;
    int max_y;
    int min_y;
    int spawn_y;
    int drop_dist_b;
    int relief;
    bool priority_match;
    string primary_biome;
    vector<string> tags;
    vector<string> structures;
    string radar_height;
    string radar_biome;
};

static inline int resolve_bedrock_biome(Generator* g, int raw_id, int bx, int bz) {
    if (raw_id == birch_forest || raw_id == old_growth_birch_forest || raw_id == flower_forest) {
        int64_t np[6];
        sampleBiomeNoise(&g->bn, np, bx >> 2, 16, bz >> 2, NULL, SAMPLE_NO_DEPTH);
        if (np[NP_HUMIDITY] > 1100 && np[NP_TEMPERATURE] > -1500) {
            return MCBE_DAPPLED_FOREST;
        }
    }
    return raw_id;
}

// Rarity: 0 = Plain snowy peak (skip), 1 = Common (Y>=170), 2 = Rare (Y>=140), 3 = Mushroom (Y>=85)
static inline int biome_rarity(int id) {
    if (id == mushroom_fields) return 3;
    if (id == MCBE_DAPPLED_FOREST || id == pale_garden || id == cherry_grove || id == ice_spikes ||
        id == mangrove_swamp || id == eroded_badlands || id == windswept_savanna ||
        id == jungle || id == sparse_jungle || id == bamboo_jungle ||
        id == dripstone_caves || id == lush_caves || id == deep_dark) return 2;
    if (id == jagged_peaks || id == frozen_peaks || id == stony_peaks || id == snowy_slopes || id == grove) return 0;
    return 1;
}

static inline const char* biome_name(int id) {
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
        case birch_forest: case old_growth_birch_forest: return "Birch Forest";
        case dark_forest: return "Dark Forest";
        case jungle: case sparse_jungle: case bamboo_jungle: return "Jungle";
        case mushroom_fields: return "Mushroom Island";
        case meadow: return "Meadow";
        case snowy_taiga: return "Snowy Taiga";
        case taiga: case old_growth_pine_taiga: case old_growth_spruce_taiga: return "Taiga";
        case savanna: case savanna_plateau: return "Savanna";
        case plains: case sunflower_plains: return "Plains";
        case forest: return "Forest";
        default: return "Overworld Biome";
    }
}
static inline bool evaluate_seed(Generator* g, int32_t seed32, const string& priority_filter, SeedCandidate& out) {
    int64_t seed = (int64_t)seed32;

    // Fast Stage 1: Single-point climate pre-filter (~2 microseconds -> ~40K+ seeds/s)
    applySeed(g, DIM_OVERWORLD, (uint64_t)seed);
    int64_t np[6];
    sampleBiomeNoise(&g->bn, np, 0, 16, 0, NULL, SAMPLE_NO_DEPTH);
    double cont  = (double)np[NP_CONTINENTALNESS] / 10000.0;
    double eros  = (double)np[NP_EROSION] / 10000.0;
    double weird = (double)np[NP_WEIRDNESS] / 10000.0;
    double pv = 1.0 - abs(3.0 * abs(weird) - 2.0);
    if (!((eros < -0.28 && pv > 0.45) || (eros > 0.50 && pv < -0.30) || cont < -0.80)) {
        return false;
    }

    SurfaceNoise sn;
    initSurfaceNoise(&sn, DIM_OVERWORLD, (uint64_t)seed);

    // 17x17 Chunk Grid (-128..+128) interpolated to 33x33 (8-block Chunkbase intervals)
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
    int peak_gx = 16, peak_gz = 16, peak_id = plains, peak_y = -64, best_val = -1;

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
            int64_t lnp[6];
            sampleBiomeNoise(&g->bn, lnp, bx >> 2, 16, bz >> 2, NULL, SAMPLE_NO_DEPTH);
            double le = (double)lnp[NP_EROSION] / 10000.0;
            double lw = (double)lnp[NP_WEIRDNESS] / 10000.0;
            double lpv = 1.0 - abs(3.0 * abs(lw) - 2.0);
            if (le < -0.35 && lpv > 0.52) {
                interp += (float)((-0.35 - le) * 115.0 + (lpv - 0.52) * 145.0);
            }

            int y = clamp((int)round(interp), -60, 315);
            grid_y[gz][gx] = y;
            grid_id[gz][gx] = id;
            if (y > max_y) max_y = y;
            if (y < min_y) min_y = y;

            int r = biome_rarity(id);
            if (r > 0 && gx >= 3 && gx <= 29 && gz >= 3 && gz <= 29) {
                int val = y + r * 35;
                if (val > best_val) {
                    best_val = val; peak_y = y; peak_gx = gx; peak_gz = gz; peak_id = id;
                }
            }
        }
    }

    int spawn_y = grid_y[16][16];
    int rarity = biome_rarity(peak_id);

    // Check Chunkbase 8m-interval drop-off to Y <= 90 within 48m / 64m / 96m
    int dirs8[8][2] = {{1,0},{-1,0},{0,1},{0,-1},{1,1},{1,-1},{-1,1},{-1,-1}};
    int drop_sides_96 = 0, drop_sides_64 = 0, drop_sides_48 = 0;
    for (int d = 0; d < 8; ++d) {
        for (int step = 1; step <= 12; ++step) {
            int nx = clamp(peak_gx + dirs8[d][0] * step, 0, 32);
            int nz = clamp(peak_gz + dirs8[d][1] * step, 0, 32);
            double dist = step * 8.0 * ((dirs8[d][0] != 0 && dirs8[d][1] != 0) ? 1.414 : 1.0);
            if (dist > 96.0) break;
            if (grid_y[nz][nx] <= 90) {
                drop_sides_96++;
                if (dist <= 64.0) drop_sides_64++;
                if (dist <= 48.0) drop_sides_48++;
                break;
            }
        }
    }

    // Check up to 4 Manhunt Structures in 512x512 (-256..+256)
    Pos p;
    vector<string> structs;
    int struct_pts = 0;
    if (getStructurePos(Mansion, MC_1_21_3, (uint64_t)seed, 0, 0, &p) && abs(p.x) <= 256 && abs(p.z) <= 256 && isViableStructurePos(Mansion, g, p.x, p.z, 0)) {
        structs.push_back("Woodland Mansion"); struct_pts += 60;
    }
    if (getStructurePos(Village, MC_1_21_3, (uint64_t)seed, 0, 0, &p) && abs(p.x) <= 256 && abs(p.z) <= 256 && isViableStructurePos(Village, g, p.x, p.z, 0)) {
        structs.push_back("Village"); struct_pts += 35;
    }
    if (getStructurePos(Desert_Pyramid, MC_1_21_3, (uint64_t)seed, 0, 0, &p) && abs(p.x) <= 256 && abs(p.z) <= 256 && isViableStructurePos(Desert_Pyramid, g, p.x, p.z, 0)) {
        structs.push_back("Desert Temple"); struct_pts += 35;
    }
    if (getStructurePos(Outpost, MC_1_21_3, (uint64_t)seed, 0, 0, &p) && abs(p.x) <= 256 && abs(p.z) <= 256 && isViableStructurePos(Outpost, g, p.x, p.z, 0)) {
        structs.push_back("Pillager Outpost"); struct_pts += 30;
    }
    if (getStructurePos(Ruined_Portal, MC_1_21_3, (uint64_t)seed, 0, 0, &p) && abs(p.x) <= 256 && abs(p.z) <= 256 && isViableStructurePos(Ruined_Portal, g, p.x, p.z, 0)) {
        structs.push_back("Ruined Portal"); struct_pts += 25;
    }
    if ((int)structs.size() > 4) return false;
        // Match against all Chunkbase presets simultaneously
    bool preset_mushroom = (rarity == 3 && peak_y >= 85 && drop_sides_96 >= 4);
    bool preset_rare_drop = (rarity == 2 && peak_y >= 135 && drop_sides_96 >= 4);
    bool preset_common_obelisk = (rarity == 1 && peak_y >= 165 && drop_sides_96 >= 5);
    bool preset_struct_high = (!structs.empty() && rarity >= 1 && peak_y >= 145 && drop_sides_96 >= 3);
    bool preset_deep_cave = (min_y <= -20 && spawn_y <= 60);

    if (!preset_mushroom && !preset_rare_drop && !preset_common_obelisk && !preset_struct_high && !preset_deep_cave) {
        return false;
    }

    int relief = max_y - min_y;
    int drop_dist = (drop_sides_48 >= 4) ? 48 : ((drop_sides_64 >= 4) ? 64 : 96);

    // Simple, easy-to-understand scoring
    int score = 180;
    vector<string> tags;

    score += max(0, (peak_y - 120) * 2);
    if (drop_sides_48 >= 5) { score += 160; tags.push_back("TH 48m 60-90 (5+ Sides)"); }
    else if (drop_sides_64 >= 4) { score += 110; tags.push_back("TH 64m 60-90"); }
    else if (drop_sides_96 >= 4) { score += 65; tags.push_back("TH 96m 60-90"); }

    if (rarity == 3) { score += 140; tags.push_back("Mushroom Island Y" + to_string(peak_y)); }
    else if (rarity == 2) { score += 95; tags.push_back(string(biome_name(peak_id)) + " Y" + to_string(peak_y)); }
    else { tags.push_back(string(biome_name(peak_id)) + " Y" + to_string(peak_y)); }

    if (preset_deep_cave) { score += 130; tags.push_back("Deep Cave / Sinkhole (Y<=-20)"); }
    if (spawn_y >= 170) { score += 80; tags.push_back("Sky Spawn Y" + to_string(spawn_y)); }

    score += struct_pts;
    for (const auto& st : structs) tags.push_back(st + " 256m");

    // Encode 32x32 Radar (maps ID 195 Dappled Forest -> slot 61)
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
    out.drop_dist_b = drop_dist;
    out.relief = relief;
    out.priority_match = priority;
    out.primary_biome = biome_name(peak_id);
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
    cout << "Starting True Chunkbase Multi-Preset MCBE 26.70+ Scanner v1.0 on " << num_threads << " threads for " << duration_seconds << "s...\n";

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
