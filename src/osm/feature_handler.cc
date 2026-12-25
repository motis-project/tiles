#include "tiles/osm/feature_handler.h"

#include "sol/sol.hpp"

#include "osm/assembler/assembler_types.h"
#include "osm/types.h"

#include "tiles/db/feature_shard.h"
#include "tiles/db/layer_names.h"
#include "tiles/db/shared_metadata.h"
#include "tiles/fixed/fixed_geometry.h"
#include "tiles/osm/pending_feature.h"
#include "tiles/osm/read_osm_geometry.h"

namespace tiles {

struct script_runner {
  explicit script_runner(std::string const& osm_profile) {
    lua_.script_file(osm_profile);
    lua_.open_libraries(sol::lib::base, sol::lib::string, sol::lib::package);

    lua_.new_usertype<pending_feature>(  //
        "pending_feature",  //
        "get_id", &pending_feature::get_id,  //
        "has_tag", &pending_feature::has_tag,  //
        "get_tag", &pending_feature::get_tag,  //
        "has_any_tag", &pending_feature::has_any_tag,  //
        "has_any_tag", &pending_feature::has_any_tag,  //
        "set_approved_min", &pending_feature::set_approved_min,  //
        "set_approved_min_by_area", &pending_feature::set_approved_min_by_area,
        "get_area_m2", &pending_feature::get_area_m2,  //
        "set_approved_full", &pending_feature::set_approved_full,  //
        "set_target_layer", &pending_feature::set_target_layer,  //
        "add_bool", &pending_feature::add_bool,  //
        "add_string", &pending_feature::add_string,  //
        "add_numeric", &pending_feature::add_numeric,  //
        "add_integer", &pending_feature::add_integer,  //
        "add_tag_as_bool", &pending_feature::add_tag_as_bool,  //
        "add_tag_as_string", &pending_feature::add_tag_as_string,  //
        "add_tag_as_numeric", &pending_feature::add_tag_as_numeric,  //
        "add_tag_as_integer", &pending_feature::add_tag_as_integer);

    process_node_ = lua_["process_node"];
    process_way_ = lua_["process_way"];
    process_area_ = lua_["process_area"];
  }

  sol::state lua_;

  sol::protected_function process_node_;
  sol::protected_function process_way_;
  sol::protected_function process_area_;
};

void check_profile(std::string const& osm_profile) {
  try {
    auto const runner = script_runner{osm_profile};
  } catch (...) {
    t_log("check_profile failed [file={}]", osm_profile);
    throw;
  }
}

feature_handler::feature_handler(
    std::string const& osm_profile, feature_shard& shard,
    layer_names_builder& layer_names_builder,
    shared_metadata_builder& shared_metadata_builder)
    : runner_{std::make_unique<script_runner>(osm_profile)},
      shard_{shard},
      layer_names_builder_{layer_names_builder},
      metadata_counts_{
          std::make_unique<shared_metadata_counts>(shared_metadata_builder)} {}

feature_handler::feature_handler(feature_handler&&) noexcept = default;
feature_handler::~feature_handler() = default;

template <typename ReadGeometry>
void handle_feature(feature_shard& shard, layer_names_builder& layer_names,
                    shared_metadata_counts& metadata_counts,
                    sol::protected_function const& process,
                    std::int64_t const id, osm_tags const tags,
                    ReadGeometry&& read_geometry) {
  auto pf = pending_feature{id, tags, read_geometry};

  sol::protected_function_result result = process(pf);
  if (!result.valid()) {
    sol::error err = result;
    std::string what = err.what();
    std::cout << "call failed, sol::error::what() is " << what << std::endl;
  }

  if (!pf.is_approved_) {
    return;
  }

  utl::verify(!pf.target_layer_.empty(),
              "feature_handler: non-empty target required for all features");

  if (!pf.geometry_) {
    pf.geometry_ = read_geometry();
  }
  if (mpark::holds_alternative<fixed_null>(*pf.geometry_)) {
    return;
  }

  pf.finish_metadata();
  metadata_counts.update(pf.metadata_);

  shard.insert(feature{static_cast<uint64_t>(pf.get_id()),
                       layer_names.get_layer_idx(pf.target_layer_),
                       pf.zoom_levels_, std::move(pf.metadata_),
                       std::move(*pf.geometry_)});
}

void feature_handler::node(std::int64_t const id, geo::fixed_latlng const pos,
                           osm_tags const tags) {
  handle_feature(shard_, layer_names_builder_, *metadata_counts_,
                 runner_->process_node_, id, tags,
                 [&] { return read_osm_geometry(pos); });
}
void feature_handler::way(osm::way const& w, osm_tags const tags) {
  handle_feature(shard_, layer_names_builder_, *metadata_counts_,
                 runner_->process_way_, w.id_, tags,
                 [&] { return read_osm_geometry(w); });
}
void feature_handler::area(osm::polygon_area const& a, osm_tags const tags) {
  handle_feature(shard_, layer_names_builder_, *metadata_counts_,
                 runner_->process_area_, a.origin_id_, tags,
                 [&] { return read_osm_geometry(a); });
}

}  // namespace tiles
