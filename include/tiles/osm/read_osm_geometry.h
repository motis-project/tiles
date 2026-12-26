#pragma once

#include <utility>

#include "geo/fixed_latlng.h"

#include "tiles/fixed/fixed_geometry.h"

namespace osm {
struct way;
struct polygon_area;
}  // namespace osm

namespace tiles {

fixed_geometry read_osm_geometry(geo::fixed_latlng);
fixed_geometry read_osm_geometry(osm::way const&);
fixed_geometry read_osm_geometry(osm::polygon_area const&);

}  // namespace tiles
