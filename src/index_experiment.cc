// Prototype: per-pack 2-tier spatial index to replace the walk-and-reject
// feature scan at high zoom.
//
//   fine tier   (e.g. z16): small features -> cell -> (feature span, anchor)
//   coarse tier (e.g. z12): big features (span > K fine cells)
//
// A feature lives in exactly one tier, indexed at every cell of that tier its
// bbox overlaps, tagged with its "home tile" (deepest tile containing the bbox,
// i.e. find_best_tile). Rendering tile Q gathers candidates from the fine +
// coarse cells overlapping its draw box.
//
// The optional "overdraw filter" keeps a candidate only if its home tile is
// nested with Q (ancestor / self / descendant) -- reproducing what the current
// quad-tree walk emits, dropping sibling features that only reach Q via the
// overdraw margin.
//
// Validates vs the current scan by diffing kept feature SETS per tile; measures
// candidate/selection/total-render deltas.
//
// argv: <db> <fine=16> <coarse=12> <k=16> <filter=1>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

#include "ankerl/unordered_dense.h"

#include "fmt/core.h"

#include "geo/tile.h"

#include "tiles/db/feature_pack.h"
#include "tiles/db/pack_file.h"
#include "tiles/db/tile_database.h"
#include "tiles/feature/deserialize.h"
#include "tiles/fixed/algo/bounding_box.h"
#include "tiles/get_tile.h"
#include "tiles/mvt/tile_builder.h"
#include "tiles/mvt/tile_spec.h"
#include "tiles/perf_counter.h"
#include "tiles/util.h"

using namespace tiles;
using namespace std::chrono;

namespace {
template <typename K, typename V>
using hash_map = ankerl::unordered_dense::map<K, V>;
template <typename K>
using hash_set = ankerl::unordered_dense::set<K>;

uint64_t key(uint32_t x, uint32_t y) {
  return (static_cast<uint64_t>(x) << 32) | y;
}

struct cell_range {
  uint32_t x0, x1, y0, y1;
  uint64_t count() const {
    return (static_cast<uint64_t>(x1 - x0) + 1) *
           (static_cast<uint64_t>(y1 - y0) + 1);
  }
};
cell_range cells_of(fixed_box const& b, uint32_t tier) {
  auto const s = 32u - tier;
  return {static_cast<uint32_t>(b.min_corner().x()) >> s,
          static_cast<uint32_t>(b.max_corner().x()) >> s,
          static_cast<uint32_t>(b.min_corner().y()) >> s,
          static_cast<uint32_t>(b.max_corner().y()) >> s};
}

// deepest tile fully containing the bbox (== find_best_tile), via common prefix
geo::tile anchor_of(fixed_box const& b) {
  auto const minx = static_cast<uint32_t>(b.min_corner().x());
  auto const maxx = static_cast<uint32_t>(b.max_corner().x());
  auto const miny = static_cast<uint32_t>(b.min_corner().y());
  auto const maxy = static_cast<uint32_t>(b.max_corner().y());
  auto const diff = std::max(minx ^ maxx, miny ^ maxy);
  auto z = diff == 0 ? 20u : (32u - static_cast<uint32_t>(std::bit_width(diff)));
  z = std::min(z, 20u);
  return geo::tile{minx >> (32u - z), miny >> (32u - z), z};
}

bool nested(geo::tile const& a, geo::tile const& q) {
  auto const zc = std::min(a.z_, q.z_);
  return (a.x_ >> (a.z_ - zc)) == (q.x_ >> (q.z_ - zc)) &&
         (a.y_ >> (a.z_ - zc)) == (q.y_ >> (q.z_ - zc));
}

using entry = std::pair<std::string_view, geo::tile>;  // feature span + anchor
struct pack_index {
  hash_map<uint64_t, std::vector<entry>> fine_, coarse_;
};
}  // namespace

int main(int argc, char** argv) {
  std::string const db_fname = argc > 1 ? argv[1] : "tiles.mdb";
  uint32_t const fine = argc > 2 ? std::stoul(argv[2]) : 16;
  uint32_t const coarse = argc > 3 ? std::stoul(argv[3]) : 12;
  uint64_t const k = argc > 4 ? std::stoull(argv[4]) : 16;
  bool const filter = argc > 5 ? std::stoi(argv[5]) != 0 : true;
  uint32_t const query_z = 17;

  auto db_env = make_tile_database(db_fname.c_str(), kDefaultSize);
  tile_db_handle db_handle{db_env};
  pack_handle const pack_handle{db_fname.c_str()};
  auto const render_ctx = make_render_ctx(db_handle);
  auto const& md = render_ctx.metadata_decoder_;

  geo::latlng const p1{49.83, 8.55}, p2{50.13, 8.74};

  auto txn = db_handle.make_txn();
  auto features_dbi = db_handle.features_dbi(txn);
  auto cursor = lmdb::cursor{txn, features_dbi};

  hash_map<uint64_t, pack_index> indexes;
  uint64_t n_features = 0, n_fine = 0, n_coarse = 0, feat_bytes = 0;

  auto const t_build = steady_clock::now();
  for (auto const& z10 : geo::make_tile_range(p1, p2, 10)) {
    pack_records_foreach(cursor, z10, [&](geo::tile const& root, auto const& rec) {
      auto& idx = indexes[key(root.x_, root.y_)];
      unpack_features(pack_handle.get(rec), [&](std::string_view feat) {
        auto const f = deserialize_feature(feat, md);
        if (!f) {
          return;
        }
        ++n_features;
        feat_bytes += feat.size();
        auto const b = bounding_box(f->geometry_);
        auto const a = anchor_of(b);
        auto const fc = cells_of(b, fine);
        if (fc.count() <= k) {
          for (auto x = fc.x0; x <= fc.x1; ++x)
            for (auto y = fc.y0; y <= fc.y1; ++y) {
              idx.fine_[key(x, y)].push_back({feat, a});
              ++n_fine;
            }
        } else {
          auto const cc = cells_of(b, coarse);
          for (auto x = cc.x0; x <= cc.x1; ++x)
            for (auto y = cc.y0; y <= cc.y1; ++y) {
              idx.coarse_[key(x, y)].push_back({feat, a});
              ++n_coarse;
            }
        }
      });
    });
  }
  auto const build_ms =
      duration_cast<milliseconds>(steady_clock::now() - t_build).count();

  uint64_t idx_candidates = 0, scan_candidates = 0, idx_kept = 0, scan_kept = 0;
  uint64_t missing = 0, extra = 0, extra_in_tile = 0, extra_overdraw = 0;
  uint64_t n_tiles = 0, tiles_mismatch = 0;
  hash_set<std::string_view> idx_set, scan_set;
  double idx_sel_ms = 0, scan_sel_ms = 0;
  double scan_render_ms = 0, idx_render_ms = 0, floor_render_ms = 0;
  uint64_t scan_bytes = 0, idx_bytes = 0;
  null_perf_counter npc;

  for (auto const& t : geo::make_tile_range(p1, p2, query_z)) {
    ++n_tiles;
    auto const box = tile_spec{t}.draw_bounds_;
    auto const pit = indexes.find(
        key(t.x_ >> (query_z - 10), t.y_ >> (query_z - 10)));

    // gather index candidates (feature spans passing the optional filter)
    auto const idx_gather = [&](auto&& emit) {
      if (pit == indexes.end()) {
        return;
      }
      auto const& idx = pit->second;
      auto const gg = [&](auto const& map, uint32_t tier) {
        auto const r = cells_of(box, tier);
        for (auto x = r.x0; x <= r.x1; ++x)
          for (auto y = r.y0; y <= r.y1; ++y) {
            auto const it = map.find(key(x, y));
            if (it == map.end()) {
              continue;
            }
            for (auto const& [feat, anchor] : it->second) {
              if (!filter || nested(anchor, t)) {
                emit(feat);
              }
            }
          }
      };
      gg(idx.fine_, fine);
      gg(idx.coarse_, coarse);
    };

    // ---- selection timing ----
    idx_set.clear();
    auto const ti0 = steady_clock::now();
    idx_gather([&](std::string_view feat) {
      ++idx_candidates;
      if (deserialize_feature(feat, md, box, query_z)) {
        idx_set.insert(feat);
      }
    });
    idx_sel_ms += duration_cast<nanoseconds>(steady_clock::now() - ti0).count() / 1e6;
    idx_kept += idx_set.size();

    scan_set.clear();
    auto const ts0 = steady_clock::now();
    pack_records_foreach(cursor, t, [&](geo::tile const& root, auto const& rec) {
      unpack_features(root, pack_handle.get(rec), t, [&](std::string_view feat) {
        ++scan_candidates;
        if (deserialize_feature(feat, md, box, query_z)) {
          scan_set.insert(feat);
        }
      });
    });
    scan_sel_ms += duration_cast<nanoseconds>(steady_clock::now() - ts0).count() / 1e6;
    scan_kept += scan_set.size();

    // ---- full render both ways ----
    auto const render = [&](auto&& gather) {
      auto const r0 = steady_clock::now();
      tile_builder builder{render_ctx, t};
      render_seaside(builder, render_ctx, t, npc);
      gather([&](std::string_view feat) {
        auto f = deserialize_feature(feat, md, box, query_z);
        if (f) {
          builder.add_feature(std::move(*f));
        }
      });
      auto const mvt = builder.finish();
      auto const bytes =
          render_ctx.compress_result_ ? compress_gzip(mvt).size() : mvt.size();
      return std::pair<uint64_t, double>{
          bytes, duration_cast<nanoseconds>(steady_clock::now() - r0).count() / 1e6};
    };

    auto const [sb, sm] = render([&](auto&& add) {
      pack_records_foreach(cursor, t, [&](geo::tile const& root, auto const& rec) {
        unpack_features(root, pack_handle.get(rec), t,
                        [&](std::string_view feat) { add(feat); });
      });
    });
    scan_bytes += sb;
    scan_render_ms += sm;

    auto const [ib, im] = render([&](auto&& add) { idx_gather(add); });
    idx_bytes += ib;
    idx_render_ms += im;

    auto const [fb, fm] = render([&](auto&& add) {
      for (auto const& feat : scan_set) add(feat);
    });
    (void)fb;
    floor_render_ms += fm;

    // ---- diff ----
    uint64_t tm = 0;
    for (auto const& p : scan_set)
      if (idx_set.find(p) == idx_set.end()) { ++missing; ++tm; }
    auto const& ins = tile_spec{t}.insert_bounds_;
    for (auto const& p : idx_set)
      if (scan_set.find(p) == scan_set.end()) {
        ++extra; ++tm;
        auto const f = deserialize_feature(p, md);
        auto const b = bounding_box(f->geometry_);
        bool const in_tile = !(b.max_corner().x() < ins.min_corner().x() ||
                               b.min_corner().x() > ins.max_corner().x() ||
                               b.max_corner().y() < ins.min_corner().y() ||
                               b.min_corner().y() > ins.max_corner().y());
        if (in_tile) ++extra_in_tile; else ++extra_overdraw;
      }
    if (tm != 0) ++tiles_mismatch;
  }

  fmt::print("=== 2-tier index experiment ===\n");
  fmt::print("db={} fine=z{} coarse=z{} k={} filter={} query=z{}\n", db_fname,
             fine, coarse, k, filter, query_z);
  fmt::print("build: {} features -> {} fine + {} coarse entries  ({} ms)\n",
             n_features, n_fine, n_coarse, build_ms);
  {
    auto const entries = n_fine + n_coarse;
    auto const fanout = static_cast<double>(entries) / static_cast<double>(n_features);
    auto const avg_feat = static_cast<double>(feat_bytes) / static_cast<double>(n_features);
    fmt::print("SIZE: feature bytes={} ({:.0f} B/feat)  fan-out={:.2f} entries/feat\n",
               feat_bytes, avg_feat, fanout);
    for (auto bpe : {4, 6, 8}) {
      auto const idx_bytes_est = entries * static_cast<uint64_t>(bpe);
      fmt::print("      @ {} B/entry: index={} MB  overhead vs feature data = {:.1f}%\n",
                 bpe, idx_bytes_est / (1024 * 1024),
                 100.0 * static_cast<double>(idx_bytes_est) / static_cast<double>(feat_bytes));
    }
  }
  fmt::print("z{} tiles: {}\n", query_z, n_tiles);
  fmt::print("SCAN : candidates={:>10}  kept={}  select={:.0f} ms\n",
             scan_candidates, scan_kept, scan_sel_ms);
  fmt::print("INDEX: candidates={:>10}  kept={}  select={:.0f} ms\n",
             idx_candidates, idx_kept, idx_sel_ms);
  fmt::print("candidate reduction: {:.1f}x   select speedup: {:.1f}x\n",
             static_cast<double>(scan_candidates) / static_cast<double>(idx_candidates),
             scan_sel_ms / idx_sel_ms);
  fmt::print(
      "TOTAL RENDER (MVT + gzip):  SCAN={:.0f} ms ({} KB)   INDEX={:.0f} ms "
      "({} KB)   ->  {:.2f}x\n",
      scan_render_ms, scan_bytes / 1024, idx_render_ms, idx_bytes / 1024,
      scan_render_ms / idx_render_ms);
  fmt::print("RENDER FLOOR (perfect selection): {:.0f} ms  -> {:.2f}x\n",
             floor_render_ms, scan_render_ms / floor_render_ms);
  fmt::print(">>> CORRECTNESS: {} tiles differ | missing={} extra={} "
             "(in_tile={} overdraw_only={})\n",
             tiles_mismatch, missing, extra, extra_in_tile, extra_overdraw);
  return 0;
}
