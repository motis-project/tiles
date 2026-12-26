#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "geo/fixed_latlng.h"

namespace osm {
struct way;
struct polygon_area;
}  // namespace osm

namespace tiles {

struct feature_shard;
struct layer_names_builder;
struct shared_metadata_builder;
struct shared_metadata_counts;
struct script_runner;

using osm_tags = std::span<std::pair<std::string_view, std::string_view> const>;

void check_profile(std::string const& osm_profile);

struct feature_handler {
  feature_handler(std::string const& osm_profile, feature_shard&,
                  layer_names_builder&, shared_metadata_builder&);

  feature_handler(feature_handler&&) noexcept;
  feature_handler(feature_handler const&) = delete;
  feature_handler& operator=(feature_handler&&) = delete;
  feature_handler& operator=(feature_handler const&) = delete;

  ~feature_handler();

  void node(std::int64_t id, geo::fixed_latlng pos, osm_tags);
  void way(osm::way const&, osm_tags);
  void area(osm::polygon_area const&, osm_tags);

private:
  std::unique_ptr<script_runner> runner_;

  feature_shard& shard_;
  layer_names_builder& layer_names_builder_;
  std::unique_ptr<shared_metadata_counts> metadata_counts_;
};

}  // namespace tiles
