#include "tiles/osm/read_osm_geometry.h"

#include <span>

#include "utl/to_vec.h"
#include "utl/verify.h"

#include "osm/assembler/assembler_types.h"
#include "osm/types.h"

#include "tiles/fixed/convert.h"
#include "tiles/util.h"

namespace tiles {

fixed_geometry read_osm_geometry(geo::fixed_latlng const pos) {
  if (!pos.valid()) {
    return fixed_null{};
  } else {
    return fixed_point{{latlng_to_fixed({pos.lat(), pos.lng()})}};
  }
}

template <typename Out>
void nodes_to_fixed(std::span<osm::node_ref const> const in, Out& out) {
  out.reserve(in.size());

  for (auto const& node : in) {
    if (node.location().valid()) {
      out.emplace_back(
          latlng_to_fixed({node.location().lat(), node.location().lng()}));
    }
  }
}

fixed_geometry read_osm_geometry(osm::way const& way) {
  fixed_polyline polyline;
  polyline.emplace_back();
  nodes_to_fixed(way.nodes(), polyline.back());

  if (polyline.back().size() < 2) {
    return fixed_null{};
  } else {
    return polyline;
  }
}

fixed_geometry read_osm_geometry(osm::polygon_area const& area) {
  fixed_polygon polygon;
  for (auto const& part : area.area_) {
    {
      auto& fixed_r = polygon.emplace_back().outer();
      nodes_to_fixed(part.get_outer(), fixed_r);

      if (!fixed_r.empty() && !(fixed_r.front() == fixed_r.back())) {
        fixed_r.push_back(fixed_r.front());
      }

      if (fixed_r.size() < 3) {
        return fixed_null{};
      }
    }

    for (auto i = 0U; i + 1U < part.offsets_.size(); ++i) {
      auto& fixed_r = polygon.back().inners().emplace_back();
      nodes_to_fixed(part.get_inner_at(i), fixed_r);

      if (!fixed_r.empty() && !(fixed_r.front() == fixed_r.back())) {
        fixed_r.push_back(fixed_r.front());
      }

      if (fixed_r.size() < 3) {
        polygon.back().inners().back().pop_back();
      }
    }
  }

  if (polygon.empty()) {
    return fixed_null{};
  }

  return polygon;
}

}  // namespace tiles
