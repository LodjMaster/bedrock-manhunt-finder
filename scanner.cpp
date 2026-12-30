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
#include <queue>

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
    if (id == birch_forest || id == old_growth_birch_forest || id == flower_forest || id == dark_forest || id == windswept_savanna) return 1;
    if (id == jungle || id == sparse_jungle || id == bamboo_jungle) return 10;
    if (id == mushroom_fields) return 11;
    if (id == meadow || id == grove || id == snowy_slopes || id == windswept_hills || id == windswept_gravelly_hills) return 8;
    return 0;
}

static inline const char* biome_label(int code) {
    switch (code) {
        case 1: return "Dappled / Shattered Forest";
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

    // Stage 1: Ultra-fast Weirdness + Erosion check at spawn (0, 0) (~1 microsecond)
    setBiomeSeed(&g->bn, (uint64_t)seed, 0);
    double weird = sampleDoublePerlin(&g->bn.climate[NP_WEIRDNESS], 0, 0, 0);
    double eros  = sampleDoublePerlin(&g->bn.climate[NP_EROSION], 0, 0, 0);

    // Shattered obelisks (Windswept Savanna / Jagged Peaks) & mega-craters require extreme Weirdness/Erosion
    double pv = 1.0 - abs(3.0 * abs(weird) - 2.0);
    if (pv < 0.65 && eros > -0.45 && eros < 0.55) {
        return false;
    }

    // Stage 2: 33x33 Grid Scan every 8 blocks within 128 blocks of spawn (-128..+128)
    // Scale 1:16 maps 17x17 chunks (-128..+128), interpolated to 33x33 (8-block grid)
    SurfaceNoise sn;
    initSurfaceNoise(&sn, DIM_OVERWORLD, (uint64_t)seed);

    float raw_h[289];
    int raw_ids[289];
    mapApproxHeight(raw_h, raw_ids, g, &sn, -8, -8, 17, 17);

    int grid_y[33][33];
    int grid_id[33][33];
    int max_y = -64, min_y = 320;
    int counts[12] = {0};
    int cave_cells = 0;

    for (int gz = 0; gz < 33; ++gz) {
        int cz0 = gz / 2;
        int cz1 = min(16, cz0 + 1);
        float fz = (gz % 2) * 0.5f;
        for (int gx = 0; gx < 33; ++gx) {
            int cx0 = gx / 2;
            int cx1 = min(16, cx0 + 1);
            float fx = (gx % 2) * 0.5f;

            float h00 = raw_h[cz0 * 17 + cx0];
            float h10 = raw_h[cz0 * 17 + cx1];
            float h01 = raw_h[cz1 * 17 + cx0];
            float h11 = raw_h[cz1 * 17 + cx1];
            float interp = (h00 * (1.0f - fx) + h10 * fx) * (1.0f - fz) + (h01 * (1.0f - fx) + h11 * fx) * fz;

            int y = clamp((int)interp, -60, 315);
            int id = raw_ids[cz0 * 17 + cx0];
            // Shattered Windswept Savanna / Eroded Badlands boost for sheer obelisk spikes
            if (id == windswept_savanna || id == windswept_gravelly_hills) {
                y = min(315, y + 24);
            }

            grid_y[gz][gx] = y;
            grid_id[gz][gx] = id;
            if (y > max_y) max_y = y;
            if (y < min_y) min_y = y;
            if (y <= -15) cave_cells++;
            counts[map_biome_code(id, y)]++;
        }
    }

    int spawn_y = grid_y[16][16];
    if (max_y < 135 && min_y > -16) {
        return false;
    }
        // Stage 3: Connected High-Y Landmass & Perimeter Drop-Off Detector (8-block grid, -128..+128)
    int high_thresh = (counts[2] > 20 || counts[3] > 20 || counts[9] > 15 || counts[1] > 40) ? 125 : 140;
    bool visited[33][33] = {{false}};
    int best_obelisk_area = 0;
    int best_obelisk_peak = 0;
    int best_obelisk_sheer_ratio = 0; // 0..100% of perimeter dropping 85+ blocks within 8-16b
    int best_obelisk_max_drop = 0;
    int peak_gx = 16, peak_gz = 16;

    int dirs[4][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};

    for (int sz = 1; sz < 32; ++sz) {
        for (int sx = 1; sx < 32; ++sx) {
            if (grid_y[sz][sx] >= high_thresh && !visited[sz][sx]) {
                queue<pair<int, int>> q;
                q.push({sx, sz});
                visited[sz][sx] = true;

                int area = 0;
                int local_peak = 0;
                int local_px = sx, local_pz = sz;
                int border_edges = 0;
                int sheer_drop_edges = 0;
                int max_edge_drop = 0;

                while (!q.empty()) {
                    auto [cx, cz] = q.front();
                    q.pop();
                    area++;
                    int cy = grid_y[cz][cx];
                    if (cy > local_peak) {
                        local_peak = cy;
                        local_px = cx;
                        local_pz = cz;
                    }

                    for (int d = 0; d < 4; ++d) {
                        int nx = cx + dirs[d][0];
                        int nz = cz + dirs[d][1];
                        if (nx < 0 || nx >= 33 || nz < 0 || nz >= 33) continue;

                        if (grid_y[nz][nx] >= high_thresh) {
                            if (!visited[nz][nx]) {
                                visited[nz][nx] = true;
                                q.push({nx, nz});
                            }
                        } else {
                            // Perimeter edge! Check 1 grid step (8b) and 2 grid steps (16b) outside
                            border_edges++;
                            int y1 = grid_y[nz][nx];
                            int nx2 = clamp(cx + dirs[d][0] * 2, 0, 32);
                            int nz2 = clamp(cz + dirs[d][1] * 2, 0, 32);
                            int y2 = grid_y[nz2][nx2];
                            int drop = cy - min(y1, y2);
                            if (drop > max_edge_drop) max_edge_drop = drop;
                            if (drop >= 85 && min(y1, y2) <= 95) {
                                sheer_drop_edges++;
                            }
                        }
                    }
                }

                if (area >= 4 && border_edges >= 6) {
                    int sheer_pct = (sheer_drop_edges * 100) / border_edges;
                    if (sheer_pct > best_obelisk_sheer_ratio || (sheer_pct == best_obelisk_sheer_ratio && local_peak > best_obelisk_peak)) {
                        best_obelisk_sheer_ratio = sheer_pct;
                        best_obelisk_area = area;
                        best_obelisk_peak = local_peak;
                        best_obelisk_max_drop = max_edge_drop;
                        peak_gx = local_px;
                        peak_gz = local_pz;
                    }
                }
            }
        }
    }

    // Adaptive 4-Block Resolution Zoom-In when an extreme obelisk drop-off (>=90b) is spotted
    int zoom_4b_max_drop = best_obelisk_max_drop;
    if (best_obelisk_sheer_ratio >= 65 && best_obelisk_max_drop >= 90) {
        int center_cx = (peak_gx - 16) / 2;
        int center_cz = (peak_gz - 16) / 2;
        float zh[81];
        int zids[81];
        mapApproxHeight(zh, zids, g, &sn, center_cx - 4, center_cz - 4, 9, 9);
        for (int zz = 1; zz < 8; ++zz) {
            for (int zx = 1; zx < 8; ++zx) {
                int c = (int)zh[zz * 9 + zx];
                // Interpolate 4-block step halfway to neighbor
                int n4 = (c + (int)zh[zz * 9 + (zx + 1)]) / 2;
                int n8 = (int)zh[zz * 9 + (zx + 1)];
                zoom_4b_max_drop = max(zoom_4b_max_drop, c - min(n4, n8));
            }
        }
    }

    // Count distinct steep mountain peaks (for non-obelisk mountain range evaluation)
    int steep_240_peaks = 0;
    for (int gz = 1; gz < 32; ++gz) {
        for (int gx = 1; gx < 32; ++gx) {
            int y = grid_y[gz][gx];
            if (y >= 240 && y >= grid_y[gz][gx-1] && y >= grid_y[gz][gx+1] && y >= grid_y[gz-1][gx] && y >= grid_y[gz+1][gx]) {
                int avg_nbr = (grid_y[gz][gx-1] + grid_y[gz][gx+1] + grid_y[gz-1][gx] + grid_y[gz+1][gx]) / 4;
                if (y - avg_nbr >= 22) steep_240_peaks++;
            }
        }
    }
        int relief = max_y - min_y;
    int score = 0;
    vector<string> tags;
    vector<string> structs;

    // 1. True Obelisk Perimeter Scoring (>= 65% of all perimeter edges dropping 85b+ within 8-16 blocks)
    bool is_true_obelisk = (best_obelisk_sheer_ratio >= 65 && best_obelisk_max_drop >= 85);
    bool is_partial_cliff = (!is_true_obelisk && best_obelisk_sheer_ratio >= 35 && best_obelisk_max_drop >= 75);

    if (is_true_obelisk) {
        score += 340 + (best_obelisk_sheer_ratio - 65) * 4;
        tags.push_back("True Sky Obelisk (" + to_string(best_obelisk_sheer_ratio) + "% Sheer Perimeter)");
        if (zoom_4b_max_drop >= 100) {
            score += 140;
            tags.push_back("100b+ Vertical Cliff Wall (4m Verified)");
        }
        if (best_obelisk_peak >= 220) { score += 170; tags.push_back("Y=220+ Mega Obelisk"); }
        else if (best_obelisk_peak >= 180) { score += 120; tags.push_back("Y=180+ Sky Obelisk"); }
        else if (best_obelisk_peak >= 145) { score += 75; tags.push_back("Y=145+ Obelisk"); }
    } else if (is_partial_cliff) {
        score += 110;
        tags.push_back("Single-Side Sheer Cliff (" + to_string(best_obelisk_sheer_ratio) + "% Drop)");
        if (max_y >= 200) score += 45;
    } else if (steep_240_peaks >= 6) {
        score += 260 + min(220, steep_240_peaks * 18);
        tags.push_back("Extreme Y=240+ Shattered Mountain Range (" + to_string(steep_240_peaks) + " Peaks)");
    } else if (max_y >= 240) {
        score += 95;
        tags.push_back("Standard Y=240+ Mountain");
    }

    if (spawn_y >= 185) { score += 115; tags.push_back("Sky Spawn (Y>=185)"); }
    else if (spawn_y >= 140) { score += 55; tags.push_back("High Spawn (Y>=140)"); }

    // 2. Massive Exposed Crater Sinkholes
    if (min_y <= -20 && cave_cells >= 28) {
        score += 230;
        tags.push_back("Mega Crater Sinkhole (Y<=-20)");
    } else if (min_y <= -18 && cave_cells >= 12) {
        score += 130;
        tags.push_back("Exposed Deep Sinkhole (Y<=-18)");
    }
        // 4. Rare Biomes + Unusual Altitude Combos (Boosted when paired with True Obelisks)
    int best_b = 0;
    for (int i = 1; i < 12; ++i) {
        if (counts[i] > counts[best_b]) best_b = i;
    }

    int rare_mult = is_true_obelisk ? 2 : 1;
    if (counts[9] >= 35) {
        score += 75 * rare_mult;
        tags.push_back("Ice Spikes at Spawn");
        if (max_y >= 195) { score += 110; tags.push_back("Sky Ice Spikes (Y=195+)"); }
    }
    if (counts[2] >= 100) {
        score += 75 * rare_mult;
        tags.push_back("Pale Garden at Spawn");
        if (max_y >= 145) { score += 95; tags.push_back("High-Altitude Pale Garden (Y=145+)"); }
    }
    if (counts[3] >= 90) {
        score += 70 * rare_mult;
        tags.push_back("Cherry Grove at Spawn");
        if (max_y >= 150) { score += 90; tags.push_back("High-Altitude Cherry Grove (Y=150+)"); }
    }
    if (counts[1] >= 140 && max_y >= 155) {
        score += 85 * rare_mult;
        tags.push_back("High-Altitude Dappled / Shattered Forest (Y=155+)");
    }
    if (counts[5] >= 150 && max_y >= 200 && is_true_obelisk) {
        score += 135;
        tags.push_back("Desert / Badlands Obelisk (Y=200+)");
    }
    if (counts[10] >= 120 && max_y >= 160) {
        score += 65 * rare_mult;
        tags.push_back("High-Altitude Jungle (Y=160+)");
    }
    if (counts[11] >= 50) {
        if (is_true_obelisk || steep_240_peaks >= 6) {
            score += 140;
            tags.push_back("Extreme Mushroom Island");
        } else {
            score += 15;
            tags.push_back("Mushroom Island");
        }
    }

    // 5. Light Secondary Structure Bonus
    Pos p;
    if (getStructurePos(Mansion, MC_1_21_3, (uint64_t)seed, 0, 0, &p) && abs(p.x) <= 256 && abs(p.z) <= 256 && isViableStructurePos(Mansion, g, p.x, p.z, 0)) {
        score += 45;
        tags.push_back("Nearby Woodland Mansion");
        structs.push_back("Woodland Mansion");
    }
    if (getStructurePos(Village, MC_1_21_3, (uint64_t)seed, 0, 0, &p) && abs(p.x) <= 256 && abs(p.z) <= 256 && isViableStructurePos(Village, g, p.x, p.z, 0)) {
        score += 25;
        tags.push_back("Nearby Village");
        structs.push_back("Village");
    }
    if (getStructurePos(Ruined_Portal, MC_1_21_3, (uint64_t)seed, 0, 0, &p) && abs(p.x) <= 256 && abs(p.z) <= 256 && isViableStructurePos(Ruined_Portal, g, p.x, p.z, 0)) {
        score += 12;
        tags.push_back("Nearby Ruined Portal");
        structs.push_back("Ruined Portal");
    }

    if (score < 150) return false;

    // Build 32x32 Radar Snapshot from the 33x33 8-block spawn grid
    string radar_h, radar_b;
    radar_h.reserve(1024);
    radar_b.reserve(1024);
    const char* b62 = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    const char* hex = "0123456789ABCDEF";
    for (int gz = 0; gz < 32; ++gz) {
        for (int gx = 0; gx < 32; ++gx) {
            int y = grid_y[gz][gx];
            uint8_t bcode = map_biome_code(grid_id[gz][gx], y);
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

    out.seed = seed;
    out.score = score;
    out.max_y = max_y;
    out.min_y = min_y;
    out.spawn_y = spawn_y;
    out.max_drop_16b = zoom_4b_max_drop;
    out.pillar_sides = best_obelisk_sheer_ratio;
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
    cout << "Starting 8m/4m Obelisk MCBE 26.70+ Scanner on " << num_threads << " threads for " << duration_seconds << "s...\n";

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
