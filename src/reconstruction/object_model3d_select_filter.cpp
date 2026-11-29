#include <reconstruction/object_model3d.hpp>
#include <reconstruction/object_model3d_ops_internal.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numeric>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include <reconstruction/neighborhood_index.hpp>
#include <runtime/execution/execution_context.hpp>

namespace mv::reconstruction {
using namespace ops_detail;

ObjectModel3DData filter_object_model_3d(const ObjectModel3DData& model, std::string_view method,
                                         std::int64_t num_neighbors, double std_mul,
                                         const NeighborhoodIndex* shared_index) {
  constexpr auto op = "filter_object_model_3d";
  validate_object_model_3d(model);
  if (method != "statistical")
    fail_value(op, "Method", "v1 supports only statistical outlier removal");
  if (num_neighbors < 1) fail_value(op, "NumNeighbors", "NumNeighbors must be >= 1");
  if (!std::isfinite(std_mul) || std_mul < 0.0) {
    fail_value(op, "StdDevMul", "StdDevMul must be finite and >= 0");
  }
  const auto k = static_cast<std::size_t>(num_neighbors);
  const std::size_t nvalid = valid_count(model);
  if (nvalid == 0) return {};
  if (nvalid < k + 1) {
    fail(core::Status::InvalidArgument, op,
         "not enough valid points for the requested neighborhood");
  }

  runtime::ExecutionContext context;
  std::optional<NeighborhoodIndex> owned_index;
  if (shared_index == nullptr) {
    owned_index.emplace(model, context.scratch_resource());
    shared_index = &*owned_index;
  }
  const auto& index = *shared_index;
  std::vector<double> means(model.points.size(), 0.0);
  std::vector<std::uint8_t> eligible(model.points.size(), 0U);
  runtime::ExecutionContext::for_each_partition(
      model.points.size(), runtime::ExecutionContext::saturated_work(model.points.size(), k),
      kObjectModelParallelWork, [&](auto range) {
        runtime::ExecutionContext local;
        NeighborhoodQueryScratch knn_scratch(local.scratch_resource());
        knn_scratch.prepare(k);
        std::vector<std::size_t> nn(k);
        std::vector<double> d2(k);
        for (std::size_t i = range.begin; i < range.end; ++i) {
          if (!point_valid(model, i)) continue;
          if (index.knn(i, k, nn.data(), d2.data(), &knn_scratch) < k) continue;
          double sum = 0.0;
          for (std::size_t j = 0; j < k; ++j)
            sum += std::sqrt(d2[j]);
          means[i] = sum / static_cast<double>(k);
          eligible[i] = 1U;
        }
      });
  std::vector<double> samples;
  samples.reserve(nvalid);
  for (std::size_t i = 0; i < model.points.size(); ++i) {
    if (eligible[i] != 0U) samples.push_back(means[i]);
  }
  if (samples.empty()) return {};
  const double mu =
      std::accumulate(samples.begin(), samples.end(), 0.0) / static_cast<double>(samples.size());
  double var = 0.0;
  for (double v : samples)
    var += (v - mu) * (v - mu);
  const double denom = samples.size() > 1 ? static_cast<double>(samples.size() - 1) : 1.0;
  const double sigma = std::sqrt(var / denom);
  const double limit = mu + std_mul * sigma;
  std::pmr::vector<std::uint8_t> keep(model.points.size(), 0U, context.scratch_resource());
  for (std::size_t i = 0; i < model.points.size(); ++i) {
    if (eligible[i] != 0U && means[i] <= limit) keep[i] = 1U;
  }
  auto out = compact_object_model_3d(model, keep.data());
  validate_object_model_3d(out);
  return out;
}

std::vector<ObjectModel3DData> connection_object_model_3d(const ObjectModel3DData& model,
                                                          double max_distance,
                                                          std::int64_t min_points,
                                                          const NeighborhoodIndex* shared_index) {
  constexpr auto op = "connection_object_model_3d";
  validate_object_model_3d(model);
  if (!std::isfinite(max_distance) || max_distance <= 0.0) {
    fail_value(op, "MaxDistance", "MaxDistance must be finite and positive");
  }
  if (min_points < 1) fail_value(op, "MinPoints", "MinPoints must be >= 1");
  const auto min_n = static_cast<std::size_t>(min_points);
  if (valid_count(model) == 0) return {};

  runtime::ExecutionContext context;
  std::optional<NeighborhoodIndex> owned_index;
  if (shared_index == nullptr) {
    owned_index.emplace(model, context.scratch_resource());
    shared_index = &*owned_index;
  }
  const auto& index = *shared_index;
  NeighborhoodVisitedState visited(index, context.scratch_resource());
  std::vector<std::uint8_t> seen(model.points.size(), 0U);
  std::vector<ObjectModel3DData> clusters;
  std::vector<std::size_t> stack;
  std::vector<std::size_t> nbrs;
  for (std::size_t seed : index.valid_indices()) {
    if (seen[seed] != 0U) continue;
    stack.clear();
    stack.push_back(seed);
    seen[seed] = 1U;
    visited.exclude(seed);
    std::vector<std::size_t> members;
    members.push_back(seed);
    while (!stack.empty()) {
      const std::size_t cur = stack.back();
      stack.pop_back();
      index.radius_unvisited(cur, max_distance, &nbrs, seen, visited);
      for (std::size_t nb : nbrs) {
        if (seen[nb] != 0U) continue;
        seen[nb] = 1U;
        visited.exclude(nb);
        stack.push_back(nb);
        members.push_back(nb);
      }
    }
    if (members.size() < min_n) continue;
    std::sort(members.begin(), members.end());
    auto cluster = compact_object_model_3d(
        model, std::span<const std::size_t>{members.data(), members.size()});
    validate_object_model_3d(cluster);
    clusters.push_back(std::move(cluster));
  }
  return clusters;
}

core::Tuple distance_object_model_3d(const ObjectModel3DData& model,
                                     const ObjectModel3DData& reference, std::string_view method,
                                     const NeighborhoodIndex* reference_index) {
  constexpr auto op = "distance_object_model_3d";
  validate_object_model_3d(model);
  validate_object_model_3d(reference);
  if (method == "primitive" || method == "triangles")
    return distance_to_surface(model, reference, method);
  core::Tuple distances;
  if (method == "points") {
    if (valid_count(reference) == 0) {
      for (std::size_t i = 0; i < model.points.size(); ++i) {
        if (point_valid(model, i)) distances.append(std::numeric_limits<double>::quiet_NaN());
      }
      return distances;
    }
    runtime::ExecutionContext context;
    std::optional<NeighborhoodIndex> owned_index;
    if (reference_index == nullptr) {
      owned_index.emplace(reference, context.scratch_resource());
      reference_index = &*owned_index;
    }
    const auto ids = collect_valid_indices(model);
    std::pmr::vector<double> slots(ids.size(), std::numeric_limits<double>::quiet_NaN(),
                                   runtime::scratch_resource());
    runtime::ExecutionContext::for_each_partition(
        ids.size(), ids.size(), kObjectModelParallelWork, [&](auto range) {
          for (std::size_t slot = range.begin; slot < range.end; ++slot) {
            std::size_t idx = 0;
            double d2 = 0.0;
            if (reference_index->nearest(model.points[ids[slot]],
                                         std::numeric_limits<double>::infinity(), &idx, &d2)) {
              slots[slot] = std::sqrt(d2);
            }
          }
        });
    for (double value : slots)
      distances.append(value);
    return distances;
  }
  if (method == "plane") {
    if (reference.primitive_kind != PrimitiveKind::Plane) {
      fail(core::Status::InvalidState, op, "reference object model has no fitted plane");
    }
    const auto& pl = reference.plane;
    const auto ids = collect_valid_indices(model);
    std::pmr::vector<double> slots(ids.size(), 0.0, runtime::scratch_resource());
    runtime::ExecutionContext::for_each_partition(
        ids.size(), ids.size(), kObjectModelParallelWork, [&](auto range) {
          for (std::size_t slot = range.begin; slot < range.end; ++slot) {
            const auto& p = model.points[ids[slot]];
            slots[slot] = pl[0] * p.x + pl[1] * p.y + pl[2] * p.z + pl[3];
          }
        });
    for (double value : slots)
      distances.append(value);
    return distances;
  }
  fail_value(op, "Method", "v1 supports only points or plane distances");
  return distances;
}

}  // namespace mv::reconstruction
