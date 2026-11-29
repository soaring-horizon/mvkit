#include "overlap_select.hpp"

#include <algorithm>
#include <memory>
#include <memory_resource>
#include <mutex>
#include <utility>
#include <vector>

#include <runtime/memory/scratch_arena.hpp>

namespace mv::shape_matching::matcher_detail {

matching::Bounds model_bounds(const ShapeModel& model) {
  matching::Bounds bounds{1e99, -1e99, 1e99, -1e99};
  for (const auto& p : model.levels().front().points) {
    bounds.top = std::min(bounds.top, p.row);
    bounds.bottom = std::max(bounds.bottom, p.row);
    bounds.left = std::min(bounds.left, p.column);
    bounds.right = std::max(bounds.right, p.column);
  }
  return bounds;
}

matching::Box model_overlap_box(const ShapeModel& model) {
  const auto build = [&] {
    runtime::ScratchArena scratch;
    std::pmr::vector<matching::Point> points{scratch.resource()};
    points.reserve(model.levels().front().points.size());
    for (const auto& p : model.levels().front().points)
      points.push_back({p.column, p.row});
    return matching::minimum_rectangle(points, scratch.resource());
  };
  if (!model.model_cache_enabled() || !model.search_cache()) return build();
  auto& cache = *model.search_cache();
  std::lock_guard lock(cache.mutex);
  if (!cache.overlap_box) cache.overlap_box = std::make_shared<const matching::Box>(build());
  return *cache.overlap_box;
}

void suppress_overlapping_matches(std::vector<MatchCandidate>& matches, const ShapeModel& model,
                                  double max_overlap, std::size_t limit,
                                  const TimeoutWatch& timeout) {
  const auto bounds = model_bounds(model);
  std::vector<std::pair<matching::Box, matching::Bounds>> accepted;
  accepted.reserve(std::min(matches.size(), limit));
  for (const auto pose : matches) {
    timeout.poll();
    const auto box = matching::box(bounds, pose, pose.scale);
    const auto aabb = matching::enclosure(box);
    const bool overlaps = std::any_of(accepted.begin(), accepted.end(), [&](const auto& previous) {
      return !matching::disjoint(aabb, previous.second) &&
             matching::overlap(box, previous.first) > max_overlap + 1e-12;
    });
    if (overlaps) continue;
    matches[accepted.size()] = pose;
    accepted.emplace_back(box, aabb);
    if (accepted.size() == limit) break;
  }
  matches.resize(accepted.size());
}

}  // namespace mv::shape_matching::matcher_detail
