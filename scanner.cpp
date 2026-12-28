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

static inline uint64_t hash64(uint64_t x) {
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

static inline double grad_noise2d(int64_t seed, double x, double z) {
    int xi = (int)floor(x);
    int zi = (int)floor(z);
    double xf = x - xi;
    double zf = z - zi;

    double u = xf * xf * xf * (xf * (xf * 6.0 - 15.0) + 10.0);
    double v = zf * zf * zf * (zf * (zf * 6.0 - 15.0) + 10.0);

    auto val = [&](int gx, int gz) -> double {
        uint64_t h = hash64((uint64_t)seed ^ ((uint64_t)gx * 73856093ULL) ^ ((uint64_t)gz * 19349663ULL));
        return ((double)(h & 0xFFFFFFULL) / 8388608.0) - 1.0;
    };

    double n00 = val(xi, zi);
    double n10 = val(xi + 1, zi);
    double n01 = val(xi, zi + 1);
    double n11 = val(xi + 1, zi + 1);

    double nx0 = n00 + u * (n10 - n00);
    double nx1 = n01 + u * (n11 - n01);
    return nx0 + v * (nx1 - nx0);
}

static inline double fbm2d(int64_t seed, double x, double z, int octaves) {
    double total = 0.0;
    double amp = 1.0;
    double max_amp = 0.0;
    double freq = 1.0;
    for (int i = 0; i < octaves; ++i) {
        total += grad_noise2d(seed + i * 1013904223LL, x * freq, z * freq) * amp;
        max_amp += amp;
        amp *= 0.5;
        freq *= 2.02;
    }
    return total / max_amp;
}

struct StructHit {
    bool found = false;
    int chunk_x = 0;
    int chunk_z = 0;
    bool variant_flag = false;
};

static inline StructHit check_region_structure(int64_t seed, int spacing, int separation, uint64_t salt, int max_chunk_radius) {
    StructHit hit;
    int range = spacing - separation;
    for (int rx = -1; rx <= 0; ++rx) {
        for (int rz = -1; rz <= 0; ++rz) {
            uint64_t h = hash64((uint64_t)seed + (uint64_t)rx * 341873128712ULL + (uint64_t)rz * 132897987541ULL + salt);
            int cx = rx * spacing + (int)(h % (uint64_t)range);
            int cz = rz * spacing + (int)((h >> 16) % (uint64_t)range);
            if (abs(cx) <= max_chunk_radius && abs(cz) <= max_chunk_radius) {
                if (hit.found) {
                    hit.variant_flag = true;
                } else {
                    hit.found = true;
                    hit.chunk_x = cx;
                    hit.chunk_z = cz;
                    hit.variant_flag = ((h >> 32) % 100) < 28;
                }
            }
        }
    }
    return hit;
}

enum BiomeCode : uint8_t {
    B_PLAINS = 0,
    B_DAPPLED_FOREST = 1,
    B_PALE_GARDEN = 2,
    B_CHERRY_GROVE = 3,
    B_JAGGED_PEAKS = 4,
    B_DESERT_BADLANDS = 5,
    B_DEEP_DARK_CAVE = 6,
    B_OCEAN_RIVER = 7,
    B_TAIGA_MEADOW = 8
};

static inline const char* biome_name(int b) {
    switch (b) {
        case B_DAPPLED_FOREST: return "Dappled Forest";
        case B_PALE_GARDEN: return "Pale Garden";
        case B_CHERRY_GROVE: return "Cherry Grove";
        case B_JAGGED_PEAKS: return "Jagged Peaks";
        case B_DESERT_BADLANDS: return "Desert / Badlands";
        case B_DEEP_DARK_CAVE: return "Exposed Deep Cave";
        case B_OCEAN_RIVER: return "Ocean / Coast";
        case B_TAIGA_MEADOW: return "Alpine Meadow";
        default: return "Plains / Forest";
    }
}

struct ColumnSample {
    int y;
    BiomeCode biome;
    bool swiss_cheese;
    bool exposed_cave;
};

static inline ColumnSample sample_column(int64_t seed, int x, int z) {
    double cont = fbm2d(seed + 11, x * 0.0018, z * 0.0018, 4);
    double eros = fbm2d(seed + 23, x * 0.0022, z * 0.0022, 4);
    double weird = fbm2d(seed + 37, x * 0.0031, z * 0.0031, 4);
    double temp = fbm2d(seed + 53, x * 0.0015, z * 0.0015, 3);
    double humid = fbm2d(seed + 71, x * 0.0015, z * 0.0015, 3);
    double detail = fbm2d(seed + 97, x * 0.014, z * 0.014, 3);
    double cave_n = fbm2d(seed + 131, x * 0.019, z * 0.019, 3);

    double pv = 1.0 - abs(3.0 * abs(weird) - 2.0);
    double amp_spike = (cont > 0.35 && eros < -0.35 && pv > 0.55) ? pow((pv - 0.50) * 2.2, 2.0) * 145.0 : 0.0;

    int y = (int)(64.0 + cont * 42.0 - eros * 38.0 + pv * 34.0 + amp_spike + detail * 14.0);

    bool exposed_cave = false;
    if (eros > 0.42 && cave_n > 0.48 && cont > -0.1) {
        int carve = (int)((cave_n - 0.45) * 210.0);
        y -= carve;
        if (y <= -15) exposed_cave = true;
    }

    y = clamp(y, -54, 285);
    bool swiss_cheese = (amp_spike > 65.0 && abs(cave_n) > 0.32);

    BiomeCode b = B_PLAINS;
    if (y <= -18 && exposed_cave) {
        b = B_DEEP_DARK_CAVE;
    } else if (cont < -0.28) {
        b = B_OCEAN_RIVER;
    } else if (y >= 195 && temp > 0.38) {
        b = B_DESERT_BADLANDS;
    } else if (y >= 185 && temp < -0.15) {
        b = B_JAGGED_PEAKS;
    } else if (temp > 0.05 && temp < 0.42 && humid > 0.12 && humid < 0.52) {
        b = B_DAPPLED_FOREST;
    } else if (humid > 0.48 && temp > -0.10 && temp < 0.30) {
        b = B_PALE_GARDEN;
    } else if (temp > -0.05 && temp < 0.35 && humid > 0.25 && y > 105) {
        b = B_CHERRY_GROVE;
    } else if (temp > 0.42 && humid < -0.15) {
        b = B_DESERT_BADLANDS;
    } else if (y > 125) {
        b = B_TAIGA_MEADOW;
    }

    return {y, b, swiss_cheese, exposed_cave};
}

static inline bool evaluate_seed(int64_t seed, const string& priority_filter, SeedCandidate& out) {
    StructHit camp     = check_region_structure(seed, 37, 8,  0x2673CA99ULL, 16);
    StructHit village  = check_region_structure(seed, 34, 8,  0x09E3779BULL, 16);
    StructHit portal   = check_region_structure(seed, 40, 15, 0x517CC1B7ULL, 16);
    StructHit outpost  = check_region_structure(seed, 32, 8,  0x85EBCA6BULL, 16);
    StructHit mansion  = check_region_structure(seed, 80, 20, 0xC2B2AE35ULL, 18);

    int coarse_max = -64, coarse_min = 320;
    int rare_hits = 0;
    for (int x = -224; x <= 224; x += 64) {
        for (int z = -224; z <= 224; z += 64) {
            ColumnSample c = sample_column(seed, x, z);
            if (c.y > coarse_max) coarse_max = c.y;
            if (c.y < coarse_min) coarse_min = c.y;
            if (c.biome == B_DAPPLED_FOREST || c.biome == B_PALE_GARDEN || c.biome == B_CHERRY_GROVE || c.exposed_cave) {
                rare_hits++;
            }
        }
    }

    int struct_count = (camp.found ? 1 : 0) + (village.found ? 1 : 0) + (portal.found ? 1 : 0) + (outpost.found ? 1 : 0) + (mansion.found ? 2 : 0);
    if (coarse_max < 142 && coarse_min > -12 && struct_count < 2 && rare_hits < 12) {
        return false;
    }

    int max_y = -64, min_y = 320;
    int counts[9] = {0};
    int swiss_count = 0;
    int cave_count = 0;
    string radar_h;
    string radar_b;
    radar_h.reserve(1024);
    radar_b.reserve(1024);

    const char* b62 = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    const char* hex = "0123456789ABCDEF";

    for (int gz = 0; gz < 32; ++gz) {
        int z = -248 + gz * 16;
        for (int gx = 0; gx < 32; ++gx) {
            int x = -248 + gx * 16;
            ColumnSample c = sample_column(seed, x, z);
            if (c.y > max_y) max_y = c.y;
            if (c.y < min_y) min_y = c.y;
            counts[c.biome]++;
            if (c.swiss_cheese) swiss_count++;
            if (c.exposed_cave) cave_count++;

            int norm_y = clamp((c.y + 64) * 61 / 320, 0, 61);
            radar_h.push_back(b62[norm_y]);
            radar_b.push_back(hex[c.biome]);
        }
    }

    int relief = max_y - min_y;
    int score = 0;
    vector<string> tags;
    vector<string> structs;

    if (max_y >= 245) { score += 95; tags.push_back("Y=250+ Sky Obelisk"); }
    else if (max_y >= 215) { score += 70; tags.push_back("Y=220+ Spire"); }
    else if (max_y >= 180) { score += 50; tags.push_back("Y=180+ Peak"); }
    else if (max_y >= 150) { score += 35; tags.push_back("Y=150+ High Terrain"); }

    if (relief >= 185) { score += 55; tags.push_back("Amplified-Style Relief"); }
    if (swiss_count >= 18) { score += 45; tags.push_back("Swiss-Cheese Overhangs"); }

    if (min_y <= -20 && cave_count >= 10) {
        score += 75;
        tags.push_back("Exposed Mega-Cave (Y<=-20)");
    } else if (min_y <= -15 && cave_count >= 4) {
        score += 45;
        tags.push_back("Deep Spawn Sinkhole");
    }

    int best_b = 0;
    for (int i = 1; i < 9; ++i) {
        if (counts[i] > counts[best_b]) best_b = i;
    }

    if (counts[B_DAPPLED_FOREST] >= 180) {
        score += 40;
        tags.push_back("Huge Dappled Forest");
        if (max_y >= 150) { score += 50; tags.push_back("High-Altitude Dappled Forest (Y=150+)"); }
    }
    if (counts[B_PALE_GARDEN] >= 220) {
        score += 45;
        tags.push_back("Massive Pale Garden");
        if (max_y >= 175) { score += 60; tags.push_back("Sky Pale Garden (Y=180+)"); }
    }
    if (counts[B_CHERRY_GROVE] >= 160) {
        score += 35;
        tags.push_back("Large Cherry Grove");
        if (max_y >= 150) { score += 45; tags.push_back("High-Altitude Cherry Grove (Y=150+)"); }
    }
    if (counts[B_DESERT_BADLANDS] >= 200 && max_y >= 215) {
        score += 65;
        tags.push_back("Desert Obelisk (Y=220+)");
    }
    if (counts[B_OCEAN_RIVER] >= 140) {
        tags.push_back("Ocean Near Spawn");
    }

    if (camp.found) {
        score += 30;
        structs.push_back("Abandoned Camp (" + to_string(camp.chunk_x * 16) + "," + to_string(camp.chunk_z * 16) + ")");
        tags.push_back("Abandoned Camp at Spawn");
        if (camp.variant_flag) {
            score += 20;
            tags.push_back("Camp Buried Copper Chest");
        }
    }
    if (village.found) {
        score += 25;
        int vy = sample_column(seed, village.chunk_x * 16, village.chunk_z * 16).y;
        structs.push_back("Village (" + to_string(village.chunk_x * 16) + "," + to_string(village.chunk_z * 16) + " Y~" + to_string(vy) + ")");
        tags.push_back("Spawn Village");
        if (vy <= -15) { score += 65; tags.push_back("Sinkhole Bottom Village"); }
        else if (vy >= 145) { score += 45; tags.push_back("High-Altitude Village"); }
    }
    if (portal.found) {
        score += 20;
        structs.push_back("Ruined Portal (" + to_string(portal.chunk_x * 16) + "," + to_string(portal.chunk_z * 16) + ")");
        tags.push_back("Spawn Ruined Portal");
    }
    if (outpost.found) {
        int oy = sample_column(seed, outpost.chunk_x * 16, outpost.chunk_z * 16).y;
        score += 25;
        structs.push_back("Pillager Outpost (" + to_string(outpost.chunk_x * 16) + "," + to_string(outpost.chunk_z * 16) + " Y~" + to_string(oy) + ")");
        if (oy >= 140) { score += 55; tags.push_back("High-Altitude Pillager Outpost"); }
    }
    if (mansion.found) {
        score += 65;
        structs.push_back("Woodland Mansion (" + to_string(mansion.chunk_x * 16) + "," + to_string(mansion.chunk_z * 16) + ")");
        tags.push_back("Spawn Woodland Mansion");
        if (mansion.variant_flag) {
            score += 75;
            tags.push_back("Double Woodland Mansion");
        }
    }

    if (score < 105) return false;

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
    out.primary_biome = biome_name(best_b);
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
    cout << "Starting MCBE 26.73+ Spawn Manhunt Scanner on " << num_threads << " threads for " << duration_seconds << "s...\n";

    atomic<uint64_t> total_checked{0};
    atomic<bool> stop_flag{false};
    mutex results_mtx;
    vector<SeedCandidate> found;

    auto start_time = chrono::steady_clock::now();

    vector<thread> workers;
    for (unsigned int t = 0; t < num_threads; ++t) {
        workers.emplace_back([&, t]() {
            random_device rd;
            uint64_t rng_state = ((uint64_t)rd() << 32) ^ (uint64_t)chrono::high_resolution_clock::now().time_since_epoch().count() ^ (t * 0x9E3779B97F4A7C15ULL);
            uint64_t local_count = 0;

            while (!stop_flag.load(memory_order_relaxed)) {
                rng_state = hash64(rng_state + 0x9E3779B97F4A7C15ULL);
                int64_t candidate_seed = ((local_count % 10) < 7)
                    ? (int64_t)(int32_t)(rng_state & 0xFFFFFFFFULL)
                    : (int64_t)rng_state;

                SeedCandidate res;
                if (evaluate_seed(candidate_seed, priority_filter, res)) {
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

    cout << "Checked " << checked << " seeds in " << fixed << setprecision(1) << secs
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
