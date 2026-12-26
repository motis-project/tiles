#include "tiles/fixed/algo/clip.h"

#include <cmath>

#include "boost/geometry.hpp"

#include "clipper2/clipper.h"

#include "utl/erase_if.h"
#include "utl/verify.h"

#include "tiles/util.h"

namespace c2 = Clipper2Lib;

namespace tiles {

fixed_geometry clip(fixed_null const&, fixed_box const&) {
  return fixed_null{};
}

fixed_geometry clip(fixed_point const& in, fixed_box const& box) {
  fixed_point out;

  for (auto const& point : in) {
    if (boost::geometry::within(point, box)) {
      out.push_back(point);
    }
  }

  if (out.empty()) {
    return fixed_null{};
  } else {
    return out;
  }
}

fixed_geometry clip(fixed_polyline const& in, fixed_box const& box) {
  fixed_polyline out;
  boost::geometry::intersection(box, in, out);

  utl::erase_if(out, [](auto const& line) { return line.size() < 2; });
  if (out.empty()) {
    return fixed_null{};
  } else {
    return out;
  }
}

fixed_polygon to_fixed_polygon2(c2::Paths64 const& paths) {
  auto const path_to_ring = [](auto const& path) {
    utl::verify(!path.empty(), "path empty");
    fixed_ring ring;
    ring.reserve(path.size() + 1);
    for (auto const& pt : path) {
      ring.emplace_back(pt.x, pt.y);
    }
    ring.emplace_back(path[0].x, path[0].y);
    return ring;
  };

  auto const inside = [](c2::Path64 const& hole, c2::Path64 const& outer) {
    for (auto const& pt : hole) {
      auto const pip = c2::PointInPolygon(pt, outer);
      if (pip != c2::PointInPolygonResult::IsOn) {
        return pip == c2::PointInPolygonResult::IsInside;
      }
    }
    return true;
  };

  auto outers = std::vector<std::pair<double, c2::Path64 const*>>{};
  auto holes = std::vector<std::pair<double, c2::Path64 const*>>{};
  for (auto const& path : paths) {
    auto const area = c2::Area(path);
    (area >= 0 ? outers : holes).emplace_back(std::abs(area), &path);
  }
  std::sort(begin(outers), end(outers));

  auto polygon = fixed_polygon{};
  polygon.resize(outers.size());
  for (auto i = 0U; i < outers.size(); ++i) {
    polygon[i].outer() = path_to_ring(*outers[i].second);
  }
  for (auto const& [hole_area, hole] : holes) {
    for (auto i = 0U; i < outers.size(); ++i) {
      if (outers[i].first > hole_area && inside(*hole, *outers[i].second)) {
        polygon[i].inners().emplace_back(path_to_ring(*hole));
        break;
      }
    }
  }
  return polygon;
}

fixed_geometry clip(fixed_polygon const& in, fixed_box const& box) {
  auto const clip = c2::Path64{{box.min_corner().x(), box.min_corner().y()},
                               {box.max_corner().x(), box.min_corner().y()},
                               {box.max_corner().x(), box.max_corner().y()},
                               {box.min_corner().x(), box.max_corner().y()}};
  c2::Paths64 subject;
  for (auto const& poly : in) {
    subject.emplace_back();

    for (auto const& pt : poly.outer()) {
      subject.back().emplace_back(pt.x(), pt.y());
    }
    subject.back().pop_back();

    for (auto const& inner : poly.inners()) {
      subject.emplace_back();
      for (auto const& pt : inner) {
        subject.back().emplace_back(pt.x(), pt.y());
      }
      subject.back().pop_back();
    }
  }

  c2::Clipper64 clpr;
  clpr.PreserveCollinear(false);
  clpr.AddSubject(subject);
  clpr.AddClip({clip});

  auto solution = c2::Paths64{};
  clpr.Execute(c2::ClipType::Intersection, c2::FillRule::EvenOdd, solution);
  auto out = to_fixed_polygon2(solution);
  if (out.empty()) {
    return fixed_null{};
  }

  boost::geometry::correct(out);
  return out;
}

fixed_geometry clip(fixed_geometry const& in, fixed_box const& box) {
  return mpark::visit([&](auto const& arg) { return clip(arg, box); }, in);
}

}  // namespace tiles
