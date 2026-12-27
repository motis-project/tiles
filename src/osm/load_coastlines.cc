#include "tiles/osm/load_coastlines.h"

#include <memory>
#include <mutex>
#include <type_traits>
#include <variant>

#include <cstdint>

#include "clipper2/clipper.h"

#include "utl/progress_tracker.h"
#include "utl/to_vec.h"

#include "tiles/db/bq_tree.h"
#include "tiles/db/feature_shard.h"
#include "tiles/db/layer_names.h"
#include "tiles/db/tile_database.h"
#include "tiles/feature/serialize.h"
#include "tiles/fixed/algo/area.h"
#include "tiles/fixed/algo/bounding_box.h"
#include "tiles/fixed/algo/clip.h"
#include "tiles/fixed/convert.h"
#include "tiles/fixed/fixed_geometry.h"
#include "tiles/mvt/tile_spec.h"
#include "tiles/osm/load_shapefile.h"
#include "tiles/util_parallel.h"

namespace c2 = Clipper2Lib;

namespace tiles {

static_assert(sizeof(std::int64_t) == sizeof(fixed_coord_t),
              "coord type problem");

struct coastline {
  coastline(fixed_box box, c2::Paths64 geo) : box_{box}, geo_{std::move(geo)} {}

  fixed_box box_;
  c2::Paths64 geo_;
};
using coastline_ptr = std::shared_ptr<coastline>;

struct geo_task {
  geo::tile tile_{};
  std::vector<coastline_ptr> coastlines_;
};

using geo_queue_t = queue_wrapper<geo_task>;
using db_queue_t = queue_wrapper<std::pair<geo::tile, std::string>>;

struct coastline_stats {
  static constexpr uint64_t kTotal = (1 << 10) * (1 << 10);

  coastline_stats() : fully_dirtside_{0}, fully_seaside_{0} {
    progress_->status("Process Coastline").out_mod(5.F).in_high(kTotal);
  }

  void report_progess(uint32_t z) const {
    progress_->increment(1ULL << (10 - z) * 1ULL << (10 - z));
  }

  void summary() const {
    t_log("fully:  seaside {}, dirtside {}", fmt::streamed(fully_seaside_),
          fmt::streamed(fully_dirtside_));
  }

  utl::progress_tracker_ptr progress_{utl::get_active_progress_tracker()};
  std::atomic_uint64_t fully_dirtside_, fully_seaside_;
};

std::ostream& operator<<(std::ostream& os, fixed_box const& box) {
  return os << "(" << box.min_corner().x() << ", " << box.min_corner().y()
            << ")(" << box.max_corner().x() << ", " << box.max_corner().y()
            << ")";
}

fixed_box bounding_box(c2::Paths64 const& geo) {
  auto min_x = std::numeric_limits<fixed_coord_t>::max();
  auto min_y = std::numeric_limits<fixed_coord_t>::max();
  auto max_x = std::numeric_limits<fixed_coord_t>::min();
  auto max_y = std::numeric_limits<fixed_coord_t>::min();

  for (auto const& path : geo) {
    for (auto const& pt : path) {
      min_x = std::min(min_x, static_cast<fixed_coord_t>(pt.x));
      min_y = std::min(min_y, static_cast<fixed_coord_t>(pt.y));
      max_x = std::max(max_x, static_cast<fixed_coord_t>(pt.x));
      max_y = std::max(max_y, static_cast<fixed_coord_t>(pt.y));
    }
  }

  return fixed_box{{min_x, min_y}, {max_x, max_y}};
}

bool touches(fixed_box const& a, fixed_box const& b) {
  return !(a.min_corner().x() > b.max_corner().x() ||
           a.max_corner().x() < b.min_corner().x()) &&
         !(a.min_corner().y() > b.max_corner().y() ||
           a.max_corner().y() < b.min_corner().y());
}

bool within(fixed_box const& outer, fixed_box const& inner) {
  return outer.min_corner().x() <= inner.min_corner().x() &&
         outer.max_corner().x() >= inner.max_corner().x() &&
         outer.min_corner().y() <= inner.min_corner().y() &&
         outer.max_corner().y() >= inner.max_corner().y();
}

c2::Path64 box_to_path(fixed_box const& box) {
  return {{box.min_corner().x(), box.min_corner().y()},
          {box.max_corner().x(), box.min_corner().y()},
          {box.max_corner().x(), box.max_corner().y()},
          {box.min_corner().x(), box.max_corner().y()}};
}

// RectClip clips every path on its own. Callers only use the result as a path
// set with the even-odd fill rule, which RectClip preserves. Collinear points
// are removed so a fully covered box comes back as exactly its four corners.
c2::Paths64 intersection(c2::Paths64 const& subject, c2::Path64 const& clip) {
  auto solution = c2::RectClip(c2::GetBounds(clip), subject);
  for (auto& path : solution) {
    path = c2::TrimCollinear(path);
  }
  std::erase_if(solution, [](auto const& path) { return path.size() < 3U; });
  return solution;
}

void to_fixed_polygon(fixed_polygon& polygon, c2::PolyPath64 const& parent) {
  auto const path_to_ring = [](c2::Path64 const& path) {
    utl::verify(!path.empty(), "path empty");
    fixed_ring ring;
    ring.reserve(path.size() + 1);
    for (auto const& pt : path) {
      ring.emplace_back(pt.x, pt.y);
    }
    ring.emplace_back(path.front().x, path.front().y);
    return ring;
  };

  for (auto const& outer_ptr : parent) {
    auto const& outer = *outer_ptr;
    utl::verify(!outer.IsHole(), "outer ring is hole");
    fixed_simple_polygon simple;
    simple.outer() = path_to_ring(outer.Polygon());

    for (auto const& inner_ptr : outer) {
      auto const& inner = *inner_ptr;
      utl::verify(inner.IsHole(), "inner ring is no hole");
      simple.inners().emplace_back(path_to_ring(inner.Polygon()));

      to_fixed_polygon(polygon, inner);
    }

    polygon.emplace_back(std::move(simple));
  }
}

std::optional<std::string> finalize_tile(
    uint64_t const id, c2::Path64 const& draw_clip,
    c2::Path64 const& insert_clip,
    std::vector<coastline_ptr> const& coastlines) {
  c2::Clipper64 clpr;
  clpr.AddSubject(c2::Paths64{draw_clip});
  for (auto const& coastline : coastlines) {
    clpr.AddClip(coastline->geo_);
  }

  c2::PolyTree64 solution;
  clpr.Execute(c2::ClipType::Difference, c2::FillRule::EvenOdd, solution);
  if (solution.Count() == 0) {
    return std::nullopt;  // covered by several coastline pieces
  }

  auto const solution_paths = c2::PolyTreeToPaths64(solution);
  if (intersection(solution_paths, insert_clip).empty()) {
    return std::nullopt;
  }

  fixed_polygon polygon;
  to_fixed_polygon(polygon, solution);

  boost::geometry::correct(polygon);
  return serialize_feature({id,
                            kLayerCoastlineIdx,
                            std::pair<uint32_t, uint32_t>{0, kMaxZoomLevel + 1},
                            {},
                            std::move(polygon)});
}

void process_coastline(
    geo_task& task, geo_queue_t& geo_q, db_queue_t& db_q,
    coastline_stats& stats,
    std::function<void(geo::tile const&)>&& seaside_appender) {
  for (auto const& child : task.tile_.direct_children()) {
    auto const insert_bounds = tile_spec{child}.insert_bounds_;
    auto const insert_clip = box_to_path(insert_bounds);

    auto const draw_bounds = tile_spec{child}.draw_bounds_;
    auto const draw_clip = box_to_path(draw_bounds);

    bool fully_dirtside = false;
    std::vector<coastline_ptr> matching;
    for (auto const& coastline : task.coastlines_) {
      if (!touches(insert_bounds, coastline->box_)) {
        continue;
      }

      if (within(insert_bounds, coastline->box_)) {
        matching.push_back(coastline);
        continue;
      }

      auto geo = intersection(coastline->geo_, draw_clip);
      if (geo.empty()) {
        continue;
      }

      if (geo.size() == 1 && geo[0].size() == 4 &&
          std::all_of(begin(geo[0]), end(geo[0]), [&draw_clip](auto const& pt) {
            return end(draw_clip) !=
                   std::find(begin(draw_clip), end(draw_clip), pt);
          })) {
        fully_dirtside = true;
        break;
      }

      matching.push_back(std::make_shared<struct coastline>(bounding_box(geo),
                                                            std::move(geo)));
    }

    if (fully_dirtside) {
      ++stats.fully_dirtside_;
      stats.report_progess(child.z_);
    } else if (matching.empty()) {
      seaside_appender(child);
      ++stats.fully_seaside_;
      stats.report_progess(child.z_);
    } else if (child.z_ < 10) {
      geo_q.enqueue(geo_task{child, std::move(matching)});
    } else {
      if (auto str = finalize_tile(tile_to_key(child),  //
                                   draw_clip, insert_clip, matching);
          str) {
        db_q.enqueue({child, std::move(*str)});
      } else {
        ++stats.fully_dirtside_;
      }
      stats.report_progess(child.z_);
    }
  }
}

void load_coastlines(tile_db_handle& db_handle, feature_shard& inserter,
                     std::string const& fname) {
  geo_queue_t geo_queue;
  db_queue_t db_queue;
  coastline_stats stats;

  auto convert_path = [](auto const& in) {
    return utl::to_vec(
        in, [](auto const& pt) { return c2::Point64{pt.x(), pt.y()}; });
  };

  {
    std::vector<coastline_ptr> coastlines;
    auto coastline_handler = [&](fixed_simple_polygon geo) {
      c2::Paths64 coastline;
      coastline.emplace_back(convert_path(geo.outer()));
      for (auto const& inner : geo.inners()) {
        coastline.emplace_back(convert_path(inner));
      }
      coastlines.emplace_back(std::make_shared<struct coastline>(
          bounding_box(geo), std::move(coastline)));
    };

    try {
      load_shapefile(fname, coastline_handler);
    } catch (...) {
      t_log("load_shapefile failed [file={}]", fname);
      throw;
    }

    constexpr auto const kInitialZoomlevel = 4ULL;
    auto it = geo::tile_iterator(kInitialZoomlevel);
    while (it->z_ == kInitialZoomlevel) {
      auto bounds = fixed_box{};
      boost::geometry::assign_inverse(bounds);
      for (auto const& child : it->direct_children()) {
        boost::geometry::expand(bounds, tile_spec{child}.insert_bounds_);
      }

      auto task = geo_task{*it, {}};
      for (auto const& coastline : coastlines) {
        if (touches(bounds, coastline->box_)) {
          task.coastlines_.push_back(coastline);
        }
      }
      geo_queue.enqueue(std::move(task));
      ++it;
    }
  }

  std::mutex fully_seaside_mutex;
  std::vector<geo::tile> fully_seaside;

  // auto const num_workers = 1;
  auto const num_workers = std::thread::hardware_concurrency();
  std::vector<std::thread> threads;
  threads.reserve(num_workers);
  for (auto i = 0ULL; i < num_workers; ++i) {
    threads.emplace_back([&] {
      while (!geo_queue.finished()) {
        geo_task task;
        if (!geo_queue.dequeue(task)) {
          continue;
        }

        process_coastline(
            task, geo_queue, db_queue, stats, [&](auto const& tile) {
              auto const lock =
                  std::lock_guard<std::mutex>(fully_seaside_mutex);
              fully_seaside.push_back(tile);
            });
        geo_queue.finish();
      }
    });
  }

  {
    while (!geo_queue.finished() || !db_queue.finished()) {
      std::pair<geo::tile, std::string> data;
      if (!db_queue.dequeue(data)) {
        continue;
      }

      inserter.insert(data.first, data.second);
      inserter.flush();
      db_queue.finish();
    }
  }

  std::for_each(begin(threads), end(threads), [](auto& t) { t.join(); });

  utl::verify(geo_queue.queue_.size_approx() == 0, "geo_queue not empty");
  utl::verify(db_queue.queue_.size_approx() == 0, "db_queue not empty");
  stats.summary();

  bq_tree seaside_tree;
  {
    auto const t = scoped_timer{"seaside_tree"};
    seaside_tree = make_bq_tree(fully_seaside);
  }
  t_log("seaside_tree with {} nodes", seaside_tree.nodes_.size());

  {
    auto txn = db_handle.make_txn();
    auto meta_dbi = db_handle.meta_dbi(txn);
    txn.put(meta_dbi, kMetaKeyFullySeasideTree, seaside_tree.string_view());
    txn.commit();
  }
}

}  // namespace tiles
