#pragma once

#include <cmath>
#include <cstddef>
#include <vector>

#include <core/region.hpp>
#include <shape_matching/operators.hpp>

#include "pyramid.hpp"

namespace mv::shape_matching::matcher_detail {

inline bool better_match(const MatchCandidate& a, const MatchCandidate& b) noexcept {
  if (a.score != b.score) return a.score > b.score;
  if (a.row != b.row) return a.row < b.row;
  if (a.column != b.column) return a.column < b.column;
  if (a.angle != b.angle) return a.angle < b.angle;
  return a.scale < b.scale;
}

inline bool origin_inside(const mv::core::Region* domain, const MatchCandidate& pose) {
  return !domain || (std::isfinite(pose.row) && std::isfinite(pose.column) &&
                     domain->contains(std::llround(pose.row), std::llround(pose.column)));
}

matching::Bounds model_bounds(const ShapeModel& model);

matching::Box model_overlap_box(const ShapeModel& model);

void suppress_overlapping_matches(std::vector<MatchCandidate>& matches, const ShapeModel& model,
                                  double max_overlap, std::size_t limit,
                                  const TimeoutWatch& timeout);

}  // namespace mv::shape_matching::matcher_detail
