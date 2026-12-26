#pragma once

#include <charconv>
#include <cstdint>
#include <algorithm>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "sol/sol.hpp"

#include "utl/erase_duplicates.h"

#include "tiles/fixed/algo/area.h"
#include "tiles/osm/feature_handler.h"
#include "tiles/osm/read_osm_geometry.h"
#include "tiles/util.h"

namespace tiles {

struct pending_feature {
  pending_feature(std::int64_t const id, osm_tags const tags,
                  std::function<fixed_geometry()> read_geometry)
      : id_{id},
        tags_{tags},
        is_approved_{false},
        read_geometry_{std::move(read_geometry)} {}

  int64_t get_id() const { return id_; }

  std::optional<std::string_view> find_tag(std::string_view const key) const {
    for (auto const& [k, v] : tags_) {
      if (k == key) {
        return v;
      }
    }
    return std::nullopt;
  }

  bool has_tag(std::string const& key, std::string const& value) {
    return value == find_tag(key).value_or("");
  }

  std::string get_tag(std::string const& key) {
    return std::string{find_tag(key).value_or("")};
  }

  bool has_any_tag(std::string const& key, sol::variadic_args va) {
    if (std::distance(va.begin(), va.end()) == 0) {
      return find_tag(key).has_value();
    } else {
      auto const actual_value = find_tag(key).value_or("");
      return std::any_of(std::begin(va), std::end(va),
                         [&actual_value](std::string const& value) {
                           return actual_value == value;
                         });
    }
  }

  void set_approved_min(uint32_t min) {
    set_approved(min, (kMaxZoomLevel + 1));
  }

  void set_approved_full() { set_approved(0, (kMaxZoomLevel + 1)); }

  // earth radius = 6371000 meters
  // map size @ zoom 20 = 4096 << 20 = 4294967296 pixel
  // 1 m = 674.14 px -> 1 m^2 = 454000 px^2
  // pairwise growing area, lower zoom_level:
  // >> max_area_1, zoom_level_1, max_area_2, zoom_level_2, ...
  void set_approved_min_by_area(sol::variadic_args va) {
    utl::verify(std::distance(va.begin(), va.end()) % 2 == 0,
                "set_approved_by_area input size not even!");

    if (!geometry_) {
      geometry_ = read_geometry_();
    }
    auto const area = tiles::area(*geometry_);

    for (auto it = va.begin(); it != va.end(); it += 2) {
      auto const limit = static_cast<fixed_coord_t>(*(it + 1));
      if (limit == -1 || area < limit) {
        set_approved_min(*it);
        break;
      }
    }
  }

  void set_approved(uint32_t min = 0, uint32_t max = (kMaxZoomLevel + 1)) {
    is_approved_ = true;
    zoom_levels_ = {min, max};
  }

  // approximate area of the feature geometry in m² (mercator-projected; the
  // internal fixed-coordinate area is px² @ z20, 1 m² ~= 454000 px², see
  // set_approved_min_by_area). Lets profiles emit e.g. Shortbread's way_area
  // so styles can gate labels by feature size.
  double get_area_m2() {
    if (!geometry_) {
      geometry_ = read_geometry_();
    }
    return static_cast<double>(tiles::area(*geometry_)) / 454000.0;
  }

  void set_target_layer(std::string target_layer) {
    target_layer_ = std::move(target_layer);
  }

  void add_bool(std::string tag, bool const v) {
    metadata_.emplace_back(std::move(tag), encode_bool(v));
  }

  void add_string(std::string tag, std::string const& v) {
    metadata_.emplace_back(std::move(tag), encode_string(v));
  }

  void add_numeric(std::string tag, double const v) {
    metadata_.emplace_back(std::move(tag), encode_numeric(v));
  }

  void add_integer(std::string tag, int64_t const v) {
    metadata_.emplace_back(std::move(tag), encode_integer(v));
  }

  void add_tag_as_bool(std::string tag) {
    if (auto const v = find_tag(tag); v.has_value()) {
      add_bool(std::move(tag), *v != "true");
    }
  }

  void add_tag_as_string(std::string tag) {
    if (auto const v = find_tag(tag); v.has_value()) {
      add_string(std::move(tag), std::string(*v));
    }
  }

  void add_tag_as_numeric(std::string tag) {
    if (auto const v = find_tag(tag); v.has_value()) {
      try {
        // from_chars for double is still not supported in 2020 :(
        add_numeric(std::move(tag), std::stod(std::string(*v)));
      } catch (...) {
      }
    }
  }

  void add_tag_as_integer(std::string tag) {
    if (auto const v = find_tag(tag); v.has_value()) {
      int64_t parsed{0};
      if (auto [p, ec] =
              std::from_chars(v->data(), v->data() + v->size(), parsed);
          ec == std::errc()) {
        add_numeric(std::move(tag), parsed);
      }
    }
  }

  void finish_metadata() {
    utl::erase_duplicates(
        metadata_, [](auto const& a, auto const& b) { return a < b; },
        [](auto const& a, auto const& b) { return a.key_ == b.key_; });
  }

  std::int64_t id_;
  osm_tags tags_;

  bool is_approved_;
  std::pair<uint32_t, uint32_t> zoom_levels_;

  std::string target_layer_;
  std::vector<metadata> metadata_;

  std::function<fixed_geometry()> read_geometry_;
  std::optional<fixed_geometry> geometry_;
};

}  // namespace tiles
