#include "tiles/osm/load_osm.h"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <atomic>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <ranges>
#include <span>
#include <string>
#include <thread>
#include <variant>
#include <vector>

#include "cista/mmap.h"

#include "osm/decoder.h"
#include "osm/hnidx/hybrid_node_index.h"
#include "osm/mp_manager.h"
#include "osm/parse_blocks.h"
#include "osm/raw_reader.h"
#include "osm/types.h"

#include "tiles/db/feature_inserter_mt.h"
#include "tiles/db/feature_shard.h"
#include "tiles/db/layer_names.h"
#include "tiles/db/shared_metadata.h"
#include "tiles/db/tile_database.h"
#include "tiles/osm/feature_handler.h"
#include "tiles/util.h"

namespace tiles {

void load_osm(tile_db_handle& db_handle, shard_pool& pool,
              std::string const& osm_fname, std::string const& osm_profile,
              std::string const& tmp_dname, size_t flush_threshold) {
  auto const pbf = osm::pbf_file{osm_fname};

  progress_tracker reader_progress;

  // Hybrid (delta-compressed) node index in two unnamed (O_TMPFILE) files.
  auto node_idx = osm::hybrid_node_idx{tmp_dname};
  auto node_idx_merger = osm::hybrid_block_merger{node_idx};

  auto mp_manager = osm::polygon_manager{/*assemble_way_polygons=*/true};

  auto layer_names = layer_names_builder{};
  auto metadata = shared_metadata_builder{flush_threshold};

  auto const make_feature_handler = [&] {
    return feature_handler{osm_profile, pool.acquire(), layer_names, metadata};
  };

  // -------- Pass 1 --------

  struct pass1_ctx {
    feature_handler& fh_;
    osm::hybrid_block_encoder enc_{};
    osm::hybrid_block nodes_{};
    std::vector<std::pair<std::string_view, std::string_view>> tags_{};
  };

  auto n_ways = std::atomic_uint64_t{0U};

  auto const t_pass1_start = std::chrono::steady_clock::now();

  reader_progress->status("Load OSM / Pass 1")
      .out_bounds(20.F, 45.F)
      .in_high(pbf.blocks_.size());

  osm::parallel_reader{pbf}
      .per_thread(make_feature_handler)
      .on_node([](pass1_ctx& ctx, std::int64_t const id, geo::latlng const& pos,
                  osm::tag_range auto&& tags) {
        auto const fixed_pos = geo::fixed_latlng::from_latlng(pos);
        ctx.enc_.node(osm::node{id, fixed_pos});
        if (std::ranges::begin(tags) != std::ranges::end(tags)) {
          ctx.tags_.clear();
          for (auto const& [k, v] : tags) {
            ctx.tags_.emplace_back(k, v);
          }
          ctx.fh_.node(id, fixed_pos, ctx.tags_);
        }
      })
      .on_way([&](pass1_ctx&, std::int64_t, osm::ref_range auto&&,
                  osm::tag_range auto&&) { ++n_ways; })
      .on_rel([&](pass1_ctx&, std::int64_t const id,
                  osm::member_range auto&& members,
                  osm::tag_range auto&& tags) {
        mp_manager.save_ways_of_relation(id, members, tags);
      })
      .on_flush(
          [](pass1_ctx& ctx) { ctx.nodes_ = std::move(ctx.enc_).finish(); })
      .collect([&](pass1_ctx&& ctx) {
        node_idx_merger.merge(std::move(ctx.nodes_));
      })
      .progress(reader_progress->update_fn())
      .run();

  // The coastline and pass-1 shards get no more inserts.
  for (auto& s : pool.shards()) {
    s.flush(0U, 0U);
  }

  node_idx_merger.finish();
  mp_manager.index_relation_members();

  auto const t_pass2_start = std::chrono::steady_clock::now();
  std::clog << "\npass1 timing = "
            << std::chrono::duration_cast<std::chrono::milliseconds>(
                   t_pass2_start - t_pass1_start)
                   .count()
            << " ms\n";

  // -------- Pass 2 --------

  struct pass2_ctx {
    feature_handler& fh_;
    std::vector<osm::way> way_buf_{};
    // One entry per buffered way: its tag key/value views (into the block
    // buffer, valid until the per-block flush).
    std::vector<std::vector<std::pair<std::string_view, std::string_view>>>
        tag_buf_{};
    std::vector<std::pair<std::string_view, std::string_view>> rel_tags_{};
  };

  reader_progress->update(0);
  reader_progress->status("Load OSM / Pass 2")
      .out_bounds(45.F, 70.F)
      .in_high(pbf.blocks_.size());
  auto ways_processed = std::atomic_uint64_t{0U};
  auto ways_done = false;
  auto rel_mtx = std::mutex{};
  auto rel_cv = std::condition_variable{};
  auto const total_ways = n_ways.load();

  auto batch_process_block_ways = [&](pass2_ctx& ctx) {
    if (ctx.way_buf_.empty()) {
      return;
    }

    osm::update_locations(node_idx, ctx.way_buf_);

    for (auto i = std::size_t{0}; i != ctx.way_buf_.size(); ++i) {
      auto& w = ctx.way_buf_[i];
      auto const& tags = ctx.tag_buf_[i];
      bool const has_tags = !tags.empty();

      if (has_tags) {
        ctx.fh_.way(w, tags);
      }

      auto const a = mp_manager.save_ways(std::move(w), tags);
      if (has_tags && a && a->valid_) {
        ctx.fh_.area(*a, tags);
      }
    }

    auto const n = ctx.way_buf_.size();
    ctx.way_buf_.clear();
    ctx.tag_buf_.clear();

    if ((ways_processed += n) >= total_ways) {
      auto lock = std::lock_guard{rel_mtx};
      ways_done = true;
      rel_cv.notify_all();
    }
  };

  osm::parallel_reader{pbf}
      .per_thread(make_feature_handler)
      .on_way([](pass2_ctx& ctx, std::int64_t const id,
                 osm::ref_range auto&& refs, osm::tag_range auto&& tags) {
        // Store for batched coordinate lookup.
        ctx.way_buf_.emplace_back(id, refs);
        auto& t = ctx.tag_buf_.emplace_back();
        for (auto const& [k, v] : tags) {
          t.emplace_back(k, v);
        }
      })
      .on_rel([&](pass2_ctx& ctx, std::int64_t const id,
                  osm::member_range auto&& members,
                  osm::tag_range auto&& tags) {
        batch_process_block_ways(ctx);  // Ways need coordinates for areas.
        {
          auto lock = std::unique_lock{rel_mtx};
          rel_cv.wait(lock, [&] { return ways_done; });
        }
        auto const a = mp_manager.assemble_area(id, members, tags);
        if (a.valid_) {
          ctx.rel_tags_.clear();
          for (auto const& [k, v] : tags) {
            ctx.rel_tags_.emplace_back(k, v);
          }
          ctx.fh_.area(a, ctx.rel_tags_);
        }
      })
      .on_flush(batch_process_block_ways)
      .collect([](pass2_ctx&&) {})
      .progress(reader_progress->update_fn())
      .run();

  std::clog << "\npass2 timing = "
            << std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now() - t_pass2_start)
                   .count()
            << " ms\n";

  // -------- Persist --------
  auto txn = db_handle.make_txn();
  layer_names.store(db_handle, txn);
  metadata.store(db_handle, txn);
  txn.commit();
}

}  // namespace tiles
