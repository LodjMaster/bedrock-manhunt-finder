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
    if (y <= -15 || id == dripstone_caves || id == lush_caves || id == deep_dark) return 6;
    if (id == ocean || id == deep_ocean || id == warm_ocean || id == lukewarm_ocean || id == cold_ocean || id == frozen_ocean || id == river) return 7;
    if (id == pale_garden) return 2;
    if (id == cherry_grove) return 3;
    if (id == ice_spikes) return 9;
    if (id == desert || id == badlands || id == eroded_badlands || id == wooded_badlands) return 5;
    if (id == windswept_savanna || id == windswept_forest || id == birch_forest || id == old_growth_birch_forest || id == dark_forest || id == flower_forest) return 1;
    if (id == jungle || id == sparse_jungle || id == bamboo_jungle) return 10;
    if (id == mushroom_fields) return 11;
    if (id == mangrove_swamp || id == swamp) return 12;
    if (id == snowy_taiga || id == grove || id == snowy_slopes) return 13;
    if (id == jagged_peaks || id == frozen_peaks || id == stony_peaks) return 4;
    if (id == meadow || id == windswept_hills || id == windswept_gravelly_hills) return 8;
    return 0;
}

static inline const char* biome_label(int code) {
    switch (code) {
        case 1: return "Dappled / Shattered Forest";
        case 2: return "Pale Garden";
        case 3: return "Cherry Grove";
        case 4: return "Jagged / Stony Peaks";
        case 5: return "Eroded Badlands / Desert";
        case 6: return "Exposed Dripstone / Crater Cave";
        case 7: return "Ocean / Coast";
        case 8: return "Windswept / Meadow";
        case 9: return "Ice Spikes";
        case 10: return "Jungle";
        case 11: return "Mushroom Island";
        case 12: return "Mangrove Swamp";
        case 13: return "Snowy Taiga / Grove";
        default: return "Plains / Taiga";
    }
}

// Predict true 3D surface elevation directly from 6D climate noise (captures floating arches & obelisks)
static inline int estimate_3d_pillar_y(double cont, double eros, double weird, int biome_id) {
    double pv = 1.0 - abs(3.0 * abs(weird) - 2.0);
    double y = 66.0 + cont * 36.0 - eros * 32.0 + pv * 30.0;

    // Extreme low erosion + high PV triggers 3D Jaggedness / Shattered pillar amplification
    if (eros < -0.35 && pv > 0.55) {
        double shatter_factor = (-0.35 - eros) * 140.0 + (pv - 0.55) * 185.0;
        if (biome_id == windswept_savanna || biome_id == eroded_badlands || biome_id == birch_forest ||
            biome_id == old_growth_birch_forest || biome_id == dark_forest || biome_id == ice_spikes ||
            biome_id == desert || biome_id == mangrove_swamp || biome_id == pale_garden || biome_id == cherry_grove) {
            shatter_factor *= 1.25;
        }
        y += shatter_factor;
    }
    // Deep crater sinkholes when high erosion meets sharp valley folding
    if (eros > 0.52 && pv < -0.35 && cont > 0.0) {
        y -= (eros - 0.50) * 195.0;
    }
    return clamp((int)y, -55, 295);
}
static inline bool evaluate_seed(Generator* g, int32_t seed32, const string& priority_filter, SeedCandidate& out) {
    int64_t seed = (int64_t)seed32;

    // Stage 1: Fast Spawn Climate Spike Probe (Checks center + 4 corners of -96..+96)
    // Catches obelisks offset from (0,0) while rejecting flat/gradual terrain in ~3 microseconds
    setBiomeSeed(&g->bn, (uint64_t)seed, 0);
    int probe_pts[5][2] = {{0, 0}, {-24, -24}, {24, -24}, {-24, 24}, {24, 24}};
    bool has_shatter_spike = false;
    for (int i = 0; i < 5; ++i) {
        double e = sampleDoublePerlin(&g->bn.climate[NP_EROSION], probe_pts[i][0], 0, probe_pts[i][1]);
        double w = sampleDoublePerlin(&g->bn.climate[NP_WEIRDNESS], probe_pts[i][0], 0, probe_pts[i][1]);
        double pv = 1.0 - abs(3.0 * abs(w) - 2.0);
        if ((e < -0.42 && pv > 0.65) || (e > 0.58 && pv < -0.35)) {
            has_shatter_spike = true;
            break;
        }
    }
    if (!has_shatter_spike) return false;

    // Stage 2: 17x17 Climate & Biome Grid across -128..+128 (16-block spacing, no mapApproxHeight smoothing)
    int grid_y[17][17];
    int grid_id[17][17];
    double grid_pv[17][17];
    double grid_eros[17][17];
    int counts[14] = {0};
    int max_y = -64, min_y = 320;
    int cave_cells = 0;

    for (int gz = 0; gz < 17; ++gz) {
        int bz = -128 + gz * 16;
        int qz = bz >> 2;
        for (int gx = 0; gx < 17; ++gx) {
            int bx = -128 + gx * 16;
            int qx = bx >> 2;

            double cont  = sampleDoublePerlin(&g->bn.climate[NP_CONTINENTALNESS], qx, 0, qz);
            double eros  = sampleDoublePerlin(&g->bn.climate[NP_EROSION], qx, 0, qz);
            double weird = sampleDoublePerlin(&g->bn.climate[NP_WEIRDNESS], qx, 0, qz);
            double pv = 1.0 - abs(3.0 * abs(weird) - 2.0);

            int id = getBiomeAt(g, 4, qx, 36, qz);
            int y = estimate_3d_pillar_y(cont, eros, weird, id);

            grid_y[gz][gx] = y;
            grid_id[gz][gx] = id;
            grid_pv[gz][gx] = pv;
            grid_eros[gz][gx] = eros;

            if (y > max_y) max_y = y;
            if (y < min_y) min_y = y;
            if (y <= -15) cave_cells++;
            counts[map_biome_code(id, y)]++;
        }
    }

    int spawn_y = grid_y[8][8];
    if (max_y < 160 && min_y > -16) return false;

    // Stage 3: Sky Obelisk & Multi-Biome Fusion Detector
    // Looks for sharp PV/Erosion snap-downs (instant 100b+ cliff drop) vs slow mountain slopes
    int best_obelisk_y = 0;
    int best_snap_drop = 0;
    int best_sheer_sides = 0;
    int best_fused_biomes = 1;
    int best_obelisk_bcode = 0;
    int dirs[4][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};

    for (int gz = 2; gz < 15; ++gz) {
        for (int gx = 2; gx < 15; ++gx) {
            int cy = grid_y[gz][gx];
            if (cy < 155) continue;

            int sheer_sides = 0;
            int max_drop = 0;
            set<int> local_biomes;
            int core_b = map_biome_code(grid_id[gz][gx], cy);
            if (core_b != 0 && core_b != 7) local_biomes.insert(core_b);

            for (int d = 0; d < 4; ++d) {
                int y1 = grid_y[gz + dirs[d][1]][gx + dirs[d][0]];
                int y2 = grid_y[gz + dirs[d][1] * 2][gx + dirs[d][0] * 2];
                int drop = cy - min(y1, y2);
                if (drop > max_drop) max_drop = drop;

                // Rapid weirdness/erosion snap within 16-32 blocks = sheer vertical obelisk wall
                double pv_drop = grid_pv[gz][gx] - grid_pv[gz + dirs[d][1] * 2][gx + dirs[d][0] * 2];
                if (drop >= 85 && (min(y1, y2) <= 95 || pv_drop >= 0.35)) {
                    sheer_sides++;
                }

                // Check if a different biome fuses right onto this obelisk wall (e.g. Ice Spikes + Forest)
                int nb1 = map_biome_code(grid_id[gz + dirs[d][1]][gx + dirs[d][0]], y1);
                if (nb1 != 0 && nb1 != 7) local_biomes.insert(nb1);
            }

            int fused = (int)local_biomes.size();
            if (sheer_sides >= 2 && (sheer_sides > best_sheer_sides || (sheer_sides == best_sheer_sides && cy + fused * 25 > best_obelisk_y + best_fused_biomes * 25))) {
                best_sheer_sides = sheer_sides;
                best_obelisk_y = cy;
                best_snap_drop = max_drop;
                best_fused_biomes = fused;
                best_obelisk_bcode = core_b;
            }
        }
    }
        int relief = max_y - min_y;
    int score = 0;
    vector<string> tags;
    vector<string> structs;

    // 1. Sky Obelisk & Rapid Weirdness-Snap Scoring (Penalizes plain snowy mountains)
    bool is_sky_obelisk = (best_sheer_sides >= 3 && best_snap_drop >= 95);
    bool is_partial_obelisk = (!is_sky_obelisk && best_sheer_sides == 2 && best_snap_drop >= 85);

    if (is_sky_obelisk) {
        score += (best_sheer_sides == 4) ? 440 : 320;
        tags.push_back(best_sheer_sides == 4 ? "4-Sided Sky Obelisk (150b Skydive)" : "3-Sided Sky Obelisk");
        if (best_snap_drop >= 125) {
            score += 130;
            tags.push_back("125b+ Instant Cliff Snap");
        }
        if (best_obelisk_y >= 220) { score += 160; tags.push_back("Y=220+ Mega Obelisk"); }
        else if (best_obelisk_y >= 185) { score += 110; tags.push_back("Y=185+ Sky Obelisk"); }
    } else if (is_partial_obelisk) {
        score += 165;
        tags.push_back("2-Sided Shattered Wall");
    }

    // 2. Multi-Biome Obelisk Fusion Bonus (e.g., Ice Spikes + Dappled Forest welded together)
    if ((is_sky_obelisk || is_partial_obelisk) && best_fused_biomes >= 3) {
        score += 260;
        tags.push_back("3-Biome Fused Obelisk!");
    } else if ((is_sky_obelisk || is_partial_obelisk) && best_fused_biomes == 2) {
        score += 155;
        tags.push_back("2-Biome Fused Obelisk");
    }

    // 3. Anti-Snowy-Mountain Spam & Biome Variety Equalizer
    int best_b = 0;
    for (int i = 1; i < 14; ++i) {
        if (counts[i] > counts[best_b]) best_b = i;
    }

    if (best_b == 4 && !is_sky_obelisk) {
        // Heavily penalize ordinary Jagged/Snowy Peaks unless it's a true 3-4 sided vertical obelisk
        score -= 140;
    }

    // Equal high-value bonuses across diverse biomes when paired with shattered/obelisk terrain
    int var_bonus = is_sky_obelisk ? 140 : (is_partial_obelisk ? 75 : 25);
    if (counts[1] >= 35)  { score += var_bonus; tags.push_back("Dappled / Shattered Forest"); }
    if (counts[9] >= 20)  { score += var_bonus + 25; tags.push_back("Ice Spikes"); }
    if (counts[5] >= 35)  { score += var_bonus + 15; tags.push_back("Eroded Badlands / Desert"); }
    if (counts[2] >= 35)  { score += var_bonus + 20; tags.push_back("Pale Garden"); }
    if (counts[3] >= 35)  { score += var_bonus; tags.push_back("Cherry Grove"); }
    if (counts[12] >= 25) { score += var_bonus + 25; tags.push_back("Mangrove Swamp"); }
    if (counts[10] >= 35) { score += var_bonus; tags.push_back("Jungle"); }
    if (counts[13] >= 35) { score += var_bonus; tags.push_back("Snowy Taiga / Grove"); }
    if (counts[11] >= 20 && (is_sky_obelisk || is_partial_obelisk)) {
        score += 185;
        tags.push_back("Shattered Mushroom Island");
    }

    // 4. Massive Exposed Crater / Dripstone Sinkholes
    if (min_y <= -20 && cave_cells >= 14) {
        score += 240;
        tags.push_back("Mega Exposed Crater / Dripstone Cave (Y<=-20)");
    } else if (min_y <= -16 && cave_cells >= 6) {
        score += 140;
        tags.push_back("Exposed Deep Sinkhole");
    }

    if (spawn_y >= 180) { score += 110; tags.push_back("Sky Spawn (Y>=180)"); }
    else if (spawn_y >= 135) { score += 50; tags.push_back("High Spawn (Y>=135)"); }

    // 5. Light Secondary Structure Bonus
    Pos p;
    if (getStructurePos(Mansion, MC_1_21_3, (uint64_t)seed, 0, 0, &p) && abs(p.x) <= 256 && abs(p.z) <= 256 && isViableStructurePos(Mansion, g, p.x, p.z, 0)) {
        score += 45; tags.push_back("Nearby Woodland Mansion"); structs.push_back("Woodland Mansion");
    }
    if (getStructurePos(Village, MC_1_21_3, (uint64_t)seed, 0, 0, &p) && abs(p.x) <= 256 && abs(p.z) <= 256 && isViableStructurePos(Village, g, p.x, p.z, 0)) {
        score += 25; tags.push_back("Nearby Village"); structs.push_back("Village");
    }

    if (score < 185) return false;
        // Build 32x32 Radar Snapshot by upsampling the 17x17 climate/biome grid
    string radar_h, radar_b;
    radar_h.reserve(1024);
    radar_b.reserve(1024);
    const char* b62 = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    const char* hex = "0123456789ABCDEF";
    for (int gz = 0; gz < 32; ++gz) {
        int sz = min(16, gz / 2);
        for (int gx = 0; gx < 32; ++gx) {
            int sx = min(16, gx / 2);
            int y = grid_y[sz][sx];
            uint8_t bcode = map_biome_code(grid_id[sz][sx], y);
            int norm_y = clamp((y + 64) * 61 / 320, 0, 61);
            radar_h.push_back(b62[norm_y]);
            radar_b.push_back(hex[bcode]);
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

    int display_b = (best_obelisk_bcode != 0) ? best_obelisk_bcode : best_b;
    out.seed = seed;
    out.score = score;
    out.max_y = max_y;
    out.min_y = min_y;
    out.spawn_y = spawn_y;
    out.max_drop_16b = best_snap_drop;
    out.pillar_sides = best_sheer_sides * 25;
    out.relief = relief;
    out.priority_match = priority;
    out.primary_biome = biome_label(display_b);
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
    cout << "Starting Multi-Biome Sky Obelisk MCBE 26.70+ Scanner on " << num_threads << " threads for " << duration_seconds << "s...\n";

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
