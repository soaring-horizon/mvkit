#include <reconstruction/object_model3d.hpp>
#include <reconstruction/object_model3d_ops_internal.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <reconstruction/neighborhood_index.hpp>
#include <runtime/execution/execution_context.hpp>

namespace mv::reconstruction::ops_detail {

void jacobi_eigen3(double a[3][3], double eval[3], double vec[3][3]) {
  for (int i = 0; i < 3; ++i) {
    for (int j = 0; j < 3; ++j)
      vec[i][j] = i == j ? 1.0 : 0.0;
  }
  for (int sweep = 0; sweep < 32; ++sweep) {
    int p = 0;
    int q = 1;
    double max_off = std::abs(a[0][1]);
    if (std::abs(a[0][2]) > max_off) {
      max_off = std::abs(a[0][2]);
      p = 0;
      q = 2;
    }
    if (std::abs(a[1][2]) > max_off) {
      max_off = std::abs(a[1][2]);
      p = 1;
      q = 2;
    }
    if (max_off < 1e-18) break;
    const double app = a[p][p];
    const double aqq = a[q][q];
    const double apq = a[p][q];
    const double tau = (aqq - app) / (2.0 * apq);
    const double t = std::copysign(1.0, tau) / (std::abs(tau) + std::sqrt(1.0 + tau * tau));
    const double c = 1.0 / std::sqrt(1.0 + t * t);
    const double s = t * c;
    a[p][p] = app - t * apq;
    a[q][q] = aqq + t * apq;
    a[p][q] = 0.0;
    a[q][p] = 0.0;
    for (int r = 0; r < 3; ++r) {
      if (r == p || r == q) continue;
      const double arp = a[r][p];
      const double arq = a[r][q];
      a[r][p] = c * arp - s * arq;
      a[p][r] = a[r][p];
      a[r][q] = s * arp + c * arq;
      a[q][r] = a[r][q];
    }
    for (int r = 0; r < 3; ++r) {
      const double vrp = vec[r][p];
      const double vrq = vec[r][q];
      vec[r][p] = c * vrp - s * vrq;
      vec[r][q] = s * vrp + c * vrq;
    }
  }
  int order[3] = {0, 1, 2};
  eval[0] = a[0][0];
  eval[1] = a[1][1];
  eval[2] = a[2][2];
  if (eval[order[0]] > eval[order[1]]) std::swap(order[0], order[1]);
  if (eval[order[1]] > eval[order[2]]) std::swap(order[1], order[2]);
  if (eval[order[0]] > eval[order[1]]) std::swap(order[0], order[1]);
  double sorted_eval[3];
  double sorted_vec[3][3];
  for (int i = 0; i < 3; ++i) {
    sorted_eval[i] = eval[order[i]];
    for (int r = 0; r < 3; ++r)
      sorted_vec[r][i] = vec[r][order[i]];
  }
  for (int i = 0; i < 3; ++i) {
    eval[i] = sorted_eval[i];
    for (int r = 0; r < 3; ++r)
      vec[r][i] = sorted_vec[r][i];
  }
}

bool pca_normal_raw(const Point3d* pts, const double* weights, std::size_t count, Point3d* normal) {
  if (count < 3) return false;
  Point3d c{0, 0, 0};
  double wsum = 0.0;
  for (std::size_t i = 0; i < count; ++i) {
    const double w = weights == nullptr ? 1.0 : weights[i];
    if (!(w > 0.0) || !std::isfinite(w)) continue;
    c.x += w * pts[i].x;
    c.y += w * pts[i].y;
    c.z += w * pts[i].z;
    wsum += w;
  }
  if (!(wsum > 0.0)) return false;
  c.x /= wsum;
  c.y /= wsum;
  c.z /= wsum;
  double cov[3][3] = {};
  for (std::size_t i = 0; i < count; ++i) {
    const double w = weights == nullptr ? 1.0 : weights[i];
    if (!(w > 0.0) || !std::isfinite(w)) continue;
    const double dx = pts[i].x - c.x;
    const double dy = pts[i].y - c.y;
    const double dz = pts[i].z - c.z;
    cov[0][0] += w * dx * dx;
    cov[0][1] += w * dx * dy;
    cov[0][2] += w * dx * dz;
    cov[1][1] += w * dy * dy;
    cov[1][2] += w * dy * dz;
    cov[2][2] += w * dz * dz;
  }
  cov[1][0] = cov[0][1];
  cov[2][0] = cov[0][2];
  cov[2][1] = cov[1][2];
  double eval[3];
  double vec[3][3];
  jacobi_eigen3(cov, eval, vec);
  const double span = std::max(std::abs(eval[2]), 1e-30);
  if (!(eval[1] > 1e-12 * span)) return false;
  *normal = {vec[0][0], vec[1][0], vec[2][0]};
  return normalize(normal);
}

bool pca_normal(const Point3d* pts, std::size_t count, Point3d* normal) {
  if (!pca_normal_raw(pts, nullptr, count, normal)) return false;
  orient_normal(normal);
  return true;
}

}  // namespace mv::reconstruction::ops_detail

namespace mv::reconstruction {
namespace {

using namespace ops_detail;

enum class NormalOrientation { Base, Viewpoint, Direction, None };

void apply_normal_orientation(Point3d* n, const Point3d& point, NormalOrientation orientation,
                              const Point3d& ref) {
  if (orientation == NormalOrientation::None) return;
  if (orientation == NormalOrientation::Base) {
    orient_normal(n);
    return;
  }
  const Point3d dir = orientation == NormalOrientation::Viewpoint ? sub(ref, point) : ref;
  if (!(length3(dir) > 1e-18)) {
    orient_normal(n);
    return;
  }
  if (dot(*n, dir) < 0.0) {
    n->x = -n->x;
    n->y = -n->y;
    n->z = -n->z;
  }
}

bool plane_from_three(const Point3d& a, const Point3d& b, const Point3d& c, Point3d* n, double* d) {
  Point3d normal = cross(sub(b, a), sub(c, a));
  if (!normalize(&normal)) return false;
  *n = normal;
  *d = -dot(normal, a);
  return true;
}

bool pca_plane(std::span<const Point3d> pts, Point3d* normal, double* d) {
  if (!pca_normal(pts.data(), pts.size(), normal)) return false;
  Point3d c{0, 0, 0};
  for (const auto& p : pts) {
    c.x += p.x;
    c.y += p.y;
    c.z += p.z;
  }
  const double n = static_cast<double>(pts.size());
  c.x /= n;
  c.y /= n;
  c.z /= n;
  *d = -(normal->x * c.x + normal->y * c.y + normal->z * c.z);
  return true;
}

bool pca_plane_weighted(std::span<const Point3d> pts, std::span<const double> weights,
                        Point3d* normal, double* d) {
  if (!pca_normal_raw(pts.data(), weights.data(), pts.size(), normal)) return false;
  orient_normal(normal);
  Point3d c{0, 0, 0};
  double wsum = 0.0;
  for (std::size_t i = 0; i < pts.size(); ++i) {
    const double w = i < weights.size() ? weights[i] : 1.0;
    if (!(w > 0.0) || !std::isfinite(w)) continue;
    c.x += w * pts[i].x;
    c.y += w * pts[i].y;
    c.z += w * pts[i].z;
    wsum += w;
  }
  if (!(wsum > 0.0)) return false;
  c.x /= wsum;
  c.y /= wsum;
  c.z /= wsum;
  *d = -(normal->x * c.x + normal->y * c.y + normal->z * c.z);
  return true;
}

struct PlaneGenOptions {
  std::uint64_t seed = 1;
  std::int64_t iterations = 200;
  bool irls = false;
  double min_inlier_ratio = 0.0;
};

PlaneGenOptions parse_plane_gen(const core::Tuple& names, const core::Tuple& values, const char* op,
                                bool ransac) {
  require_matching_gen_params(names, values, op);
  PlaneGenOptions options;
  bool seen_seed = false;
  bool seen_iterations = false;
  bool seen_irls = false;
  bool seen_ratio = false;
  for (std::size_t i = 0; i < names.size(); ++i) {
    const std::string name(names.string_view(i));
    if (!ransac) fail_value(op, "GenParamName", "Type plane does not accept generic parameters");
    const auto& value = values.at(i);
    if (name == "seed") {
      mark_seen(&seen_seed, op, "seed");
      const auto seed = parse_int_gen(value, op, "seed");
      if (seed < 0) fail_value(op, "seed", "seed must be >= 0");
      options.seed = static_cast<std::uint64_t>(seed);
    } else if (name == "iterations") {
      mark_seen(&seen_iterations, op, "iterations");
      options.iterations = parse_int_gen(value, op, "iterations");
      if (options.iterations < 1) fail_value(op, "iterations", "iterations must be >= 1");
    } else if (name == "irls") {
      mark_seen(&seen_irls, op, "irls");
      options.irls = parse_boolean_gen(value, op, "irls");
    } else if (name == "min_inlier_ratio") {
      mark_seen(&seen_ratio, op, "min_inlier_ratio");
      options.min_inlier_ratio = parse_real_gen(value, op, "min_inlier_ratio");
      if (options.min_inlier_ratio < 0.0 || options.min_inlier_ratio > 1.0) {
        fail_value(op, "min_inlier_ratio", "min_inlier_ratio must be in [0, 1]");
      }
    } else {
      fail_value(op, "GenParamName", "unknown generic parameter");
    }
  }
  return options;
}

struct NormalGenOptions {
  bool have_radius = false;
  double radius = 0.0;
  NormalOrientation orientation = NormalOrientation::Base;
  Point3d viewpoint{};
  Point3d direction{};
  bool have_viewpoint[3]{};
  bool have_direction[3]{};
};

NormalGenOptions parse_normal_gen(const core::Tuple& names, const core::Tuple& values,
                                  const char* op, bool radius_method) {
  require_matching_gen_params(names, values, op);
  NormalGenOptions options;
  bool seen_radius = false;
  bool seen_orientation = false;
  for (std::size_t i = 0; i < names.size(); ++i) {
    const std::string name(names.string_view(i));
    const auto& value = values.at(i);
    if (name == "radius") {
      mark_seen(&seen_radius, op, "radius");
      options.have_radius = true;
      options.radius = parse_real_gen(value, op, "radius");
      if (!(options.radius > 0.0)) fail_value(op, "radius", "radius must be finite and positive");
    } else if (name == "orientation") {
      mark_seen(&seen_orientation, op, "orientation");
      if (value.kind() != core::ValueKind::String) {
        fail_value(op, "orientation", "orientation must be a string");
      }
      const std::string text(value.as_string().view());
      if (text == "base")
        options.orientation = NormalOrientation::Base;
      else if (text == "viewpoint")
        options.orientation = NormalOrientation::Viewpoint;
      else if (text == "direction")
        options.orientation = NormalOrientation::Direction;
      else if (text == "none")
        options.orientation = NormalOrientation::None;
      else
        fail_value(op, "orientation", "orientation must be base, viewpoint, direction, or none");
    } else if (name == "viewpoint_x" || name == "viewpoint_y" || name == "viewpoint_z") {
      const int axis = name == "viewpoint_x" ? 0 : name == "viewpoint_y" ? 1 : 2;
      mark_seen(&options.have_viewpoint[axis], op, name.c_str());
      const double number = parse_real_gen(value, op, name.c_str());
      if (axis == 0)
        options.viewpoint.x = number;
      else if (axis == 1)
        options.viewpoint.y = number;
      else
        options.viewpoint.z = number;
    } else if (name == "direction_x" || name == "direction_y" || name == "direction_z") {
      const int axis = name == "direction_x" ? 0 : name == "direction_y" ? 1 : 2;
      mark_seen(&options.have_direction[axis], op, name.c_str());
      const double number = parse_real_gen(value, op, name.c_str());
      if (axis == 0)
        options.direction.x = number;
      else if (axis == 1)
        options.direction.y = number;
      else
        options.direction.z = number;
    } else {
      fail_value(op, "GenParamName", "unknown generic parameter");
    }
  }
  if (radius_method) {
    if (!options.have_radius) fail_value(op, "radius", "Method radius requires GenParam radius");
  } else if (options.have_radius) {
    fail_value(op, "radius", "radius is only valid for Method radius");
  }
  const bool any_viewpoint =
      options.have_viewpoint[0] || options.have_viewpoint[1] || options.have_viewpoint[2];
  const bool any_direction =
      options.have_direction[0] || options.have_direction[1] || options.have_direction[2];
  if (options.orientation == NormalOrientation::Viewpoint) {
    if (!(options.have_viewpoint[0] && options.have_viewpoint[1] && options.have_viewpoint[2])) {
      fail_value(op, "viewpoint",
                 "orientation viewpoint requires viewpoint_x, viewpoint_y, viewpoint_z");
    }
  } else if (any_viewpoint) {
    fail_value(op, "viewpoint", "viewpoint_* is only valid for orientation viewpoint");
  }
  if (options.orientation == NormalOrientation::Direction) {
    if (!(options.have_direction[0] && options.have_direction[1] && options.have_direction[2])) {
      fail_value(op, "direction",
                 "orientation direction requires direction_x, direction_y, direction_z");
    }
    if (!normalize(&options.direction)) {
      fail_value(op, "direction", "direction must be a non-zero vector");
    }
  } else if (any_direction) {
    fail_value(op, "direction", "direction_* is only valid for orientation direction");
  }
  return options;
}

bool fit_plane_ransac(const ObjectModel3DData& model, double max_distance,
                      const PlaneGenOptions& options, Point3d* n, double* d,
                      std::pmr::vector<std::uint8_t>* keep, std::size_t* inliers, double* rss,
                      const char* op) {
  const auto ids = collect_valid_indices(model);
  if (ids.size() < 3)
    fail(core::Status::InvalidState, op, "plane fit needs at least three valid points");
  std::vector<Point3d> pts;
  pts.reserve(ids.size());
  for (std::size_t id : ids)
    pts.push_back(model.points[id]);

  Lcg rng(options.seed);
  std::size_t best_count = 0;
  double best_rss = std::numeric_limits<double>::infinity();
  Point3d best_n{};
  double best_d = 0.0;
  bool found = false;
  for (std::int64_t iter = 0; iter < options.iterations; ++iter) {
    std::size_t a = rng.index(pts.size());
    std::size_t b = rng.index(pts.size());
    std::size_t c = rng.index(pts.size());
    int tries = 0;
    while ((a == b || a == c || b == c) && tries < 32) {
      b = rng.index(pts.size());
      c = rng.index(pts.size());
      ++tries;
    }
    if (a == b || a == c || b == c) continue;
    Point3d sample_n{};
    double sample_d = 0.0;
    if (!plane_from_three(pts[a], pts[b], pts[c], &sample_n, &sample_d)) continue;
    std::size_t count = 0;
    double sample_rss = 0.0;
    for (const auto& p : pts) {
      const double res = sample_n.x * p.x + sample_n.y * p.y + sample_n.z * p.z + sample_d;
      if (std::abs(res) <= max_distance) {
        sample_rss += res * res;
        ++count;
      }
    }
    if (count < 3) continue;
    if (!found || count > best_count || (count == best_count && sample_rss < best_rss)) {
      found = true;
      best_count = count;
      best_rss = sample_rss;
      best_n = sample_n;
      best_d = sample_d;
    }
  }
  if (!found) fail(core::Status::InvalidState, op, "plane RANSAC found no inlier set");

  auto collect = [&](const Point3d& nn, double dd, std::vector<Point3d>* inlier_pts) {
    inlier_pts->clear();
    keep->assign(model.points.size(), 0U);
    std::size_t count = 0;
    double sum = 0.0;
    for (std::size_t i = 0; i < model.points.size(); ++i) {
      if (!point_valid(model, i)) continue;
      const double res =
          nn.x * model.points[i].x + nn.y * model.points[i].y + nn.z * model.points[i].z + dd;
      if (std::abs(res) <= max_distance) {
        (*keep)[i] = 1U;
        inlier_pts->push_back(model.points[i]);
        sum += res * res;
        ++count;
      }
    }
    *inliers = count;
    *rss = sum;
  };

  std::vector<Point3d> inlier_pts;
  collect(best_n, best_d, &inlier_pts);
  if (inlier_pts.size() < 3)
    fail(core::Status::InvalidState, op, "plane fit produced fewer than three inliers");
  if (!pca_plane(inlier_pts, n, d))
    fail(core::Status::InvalidState, op, "inliers are degenerate for a plane");
  collect(*n, *d, &inlier_pts);
  if (inlier_pts.size() < 3)
    fail(core::Status::InvalidState, op, "plane fit produced fewer than three inliers");

  if (options.irls) {
    std::vector<double> weights(inlier_pts.size(), 1.0);
    for (int it = 0; it < 8; ++it) {
      if (!pca_plane_weighted(inlier_pts, weights, n, d)) {
        fail(core::Status::InvalidState, op, "inliers are degenerate for a plane");
      }
      for (std::size_t i = 0; i < inlier_pts.size(); ++i) {
        const double res =
            n->x * inlier_pts[i].x + n->y * inlier_pts[i].y + n->z * inlier_pts[i].z + *d;
        weights[i] = huber_weight(res, max_distance);
      }
    }
    collect(*n, *d, &inlier_pts);
    if (inlier_pts.size() < 3)
      fail(core::Status::InvalidState, op, "plane fit produced fewer than three inliers");
    // 保留 IRLS 的加权结果，只更新最终内点与统计，不能再用无权 PCA 覆盖。
  }

  const auto required = std::max(
      std::size_t{3}, static_cast<std::size_t>(
                          std::ceil(options.min_inlier_ratio * static_cast<double>(ids.size()))));
  if (*inliers < required)
    fail(core::Status::InvalidState, op, "plane RANSAC inlier ratio is below min_inlier_ratio");
  return true;
}

}  // namespace

ObjectModel3DData surface_normals_object_model_3d(const ObjectModel3DData& model,
                                                  std::string_view method,
                                                  std::int64_t num_neighbors,
                                                  const core::Tuple& gen_param_name,
                                                  const core::Tuple& gen_param_value,
                                                  const NeighborhoodIndex* shared_index) {
  constexpr auto op = "surface_normals_object_model_3d";
  validate_object_model_3d(model);
  const bool knn = method == "knn";
  const bool radius = method == "radius";
  if (!knn && !radius) fail_value(op, "Method", "v1 supports knn or radius normals");
  const auto options = parse_normal_gen(gen_param_name, gen_param_value, op, radius);
  if (knn && num_neighbors < 3) fail_value(op, "NumNeighbors", "NumNeighbors must be >= 3");
  const auto k = knn ? static_cast<std::size_t>(num_neighbors) : std::size_t{0};
  const std::size_t nvalid = valid_count(model);
  if (nvalid == 0) {
    ObjectModel3DData out = model;
    out.normals.clear();
    return out;
  }
  if (knn && nvalid < k + 1) {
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
  ObjectModel3DData out = model;
  out.normals.assign(out.points.size(), Point3d{});
  const Point3d orient_ref =
      options.orientation == NormalOrientation::Viewpoint ? options.viewpoint : options.direction;
  const std::size_t work =
      knn ? runtime::ExecutionContext::saturated_work(model.points.size(), k) : model.points.size();
  runtime::ExecutionContext::for_each_partition(
      model.points.size(), work, kObjectModelParallelWork, [&](auto range) {
        runtime::ExecutionContext local;
        NeighborhoodQueryScratch knn_scratch(local.scratch_resource());
        if (knn) knn_scratch.prepare(k);
        std::vector<std::size_t> nn(knn ? k : 0);
        std::vector<double> d2(knn ? k : 0);
        std::vector<std::size_t> nbrs;
        std::vector<Point3d> pts;
        pts.reserve(knn ? k + 1 : 16);
        for (std::size_t i = range.begin; i < range.end; ++i) {
          if (!point_valid(model, i)) continue;
          pts.clear();
          pts.push_back(model.points[i]);
          if (knn) {
            const std::size_t found = index.knn(i, k, nn.data(), d2.data(), &knn_scratch);
            for (std::size_t j = 0; j < found; ++j)
              pts.push_back(model.points[nn[j]]);
          } else {
            index.radius(i, options.radius, &nbrs);
            for (std::size_t nb : nbrs)
              pts.push_back(model.points[nb]);
          }
          Point3d n{};
          if (pca_normal_raw(pts.data(), nullptr, pts.size(), &n)) {
            apply_normal_orientation(&n, model.points[i], options.orientation, orient_ref);
            out.normals[i] = n;
          }
        }
      });
  validate_object_model_3d(out);
  return out;
}

ObjectModel3DData fit_primitives_object_model_3d(const ObjectModel3DData& model,
                                                 std::string_view type, double max_distance,
                                                 const core::Tuple& gen_param_name,
                                                 const core::Tuple& gen_param_value) {
  constexpr auto op = "fit_primitives_object_model_3d";
  validate_object_model_3d(model);
  if (type == "sphere" || type == "sphere_ransac" || type == "cylinder" ||
      type == "cylinder_ransac")
    return fit_curved_primitive(model, type, max_distance, gen_param_name, gen_param_value);
  const bool ransac = type == "plane_ransac";
  if (type != "plane" && !ransac) fail_value(op, "Type", "v1 supports plane or plane_ransac");
  if (!std::isfinite(max_distance) || max_distance <= 0.0) {
    fail_value(op, "MaxDistance", "MaxDistance must be finite and positive");
  }
  const auto options = parse_plane_gen(gen_param_name, gen_param_value, op, ransac);
  runtime::ExecutionContext context;
  std::pmr::vector<std::uint8_t> keep(model.points.size(), 0U, context.scratch_resource());
  Point3d n{};
  double d = 0.0;
  std::size_t inliers = 0;
  double rss = 0.0;
  if (ransac) {
    fit_plane_ransac(model, max_distance, options, &n, &d, &keep, &inliers, &rss, op);
  } else {
    std::vector<Point3d> pts;
    pts.reserve(model.points.size());
    for (std::size_t i = 0; i < model.points.size(); ++i) {
      if (point_valid(model, i)) pts.push_back(model.points[i]);
    }
    if (pts.size() < 3)
      fail(core::Status::InvalidState, op, "plane fit needs at least three valid points");
    if (!pca_plane(pts, &n, &d))
      fail(core::Status::InvalidState, op, "points are degenerate for a plane");
    for (std::size_t i = 0; i < model.points.size(); ++i) {
      if (!point_valid(model, i)) continue;
      const double res =
          n.x * model.points[i].x + n.y * model.points[i].y + n.z * model.points[i].z + d;
      if (std::abs(res) <= max_distance) {
        keep[i] = 1U;
        rss += res * res;
        ++inliers;
      }
    }
    if (inliers < 3)
      fail(core::Status::InvalidState, op, "plane fit produced fewer than three inliers");
  }
  auto out = compact_object_model_3d(model, keep.data());
  out.primitive_kind = PrimitiveKind::Plane;
  out.plane = {n.x, n.y, n.z, d};
  out.primitive_num_inliers = inliers;
  out.primitive_rms = std::sqrt(rss / static_cast<double>(inliers));
  validate_object_model_3d(out);
  return out;
}

ObjectModel3DData intersect_plane_object_model_3d(const ObjectModel3DData& model, double nx,
                                                  double ny, double nz, double d) {
  constexpr auto op = "intersect_plane_object_model_3d";
  validate_object_model_3d(model);
  if (!std::isfinite(nx) || !std::isfinite(ny) || !std::isfinite(nz) || !std::isfinite(d)) {
    fail_value(op, "Plane", "plane coefficients must be finite");
  }
  Point3d n{nx, ny, nz};
  if (!normalize(&n)) fail_value(op, "Plane", "plane normal is degenerate");
  d /= length3({nx, ny, nz});
  if (model.triangles.empty()) {
    fail(core::Status::InvalidState, op, "plane intersection requires triangle topology");
  }

  auto signed_d = [&](const Point3d& p) {
    return n.x * p.x + n.y * p.y + n.z * p.z + d;
  };
  ObjectModel3DData out;
  out.points.reserve(model.triangles.size() * 2);
  // 源边穿越产生一个输出顶点，由相邻面共享；键按拓扑，不模糊合并不相连表面。
  std::map<std::array<std::uint32_t, 2>, std::uint32_t> intersections;
  std::set<std::array<std::uint32_t, 2>> segments;

  struct CrossedLine {
    std::array<std::uint32_t, 2> vertices;
    std::array<bool, 2> from_positive;
  };

  std::vector<CrossedLine> crossed_lines;
  for (const auto& tri : model.triangles) {
    if (!point_valid(model, tri[0]) || !point_valid(model, tri[1]) || !point_valid(model, tri[2])) {
      continue;
    }
    const Point3d p[3] = {model.points[tri[0]], model.points[tri[1]], model.points[tri[2]]};
    const double s[3] = {signed_d(p[0]), signed_d(p[1]), signed_d(p[2])};
    if (!std::isfinite(s[0]) || !std::isfinite(s[1]) || !std::isfinite(s[2])) continue;
    const bool positive = s[0] > 1e-12 || s[1] > 1e-12 || s[2] > 1e-12;
    const bool negative = s[0] < -1e-12 || s[1] < -1e-12 || s[2] < -1e-12;
    // 仅接触平面的边/顶点不属于穿越。
    if (!positive || !negative) continue;
    Point3d hits[2];
    std::array<std::uint32_t, 2> keys[2];
    std::array<bool, 2> from_positive{};
    int nh = 0;
    for (int e = 0; e < 3; ++e) {
      const int a = e;
      const int b = (e + 1) % 3;
      if (s[a] * s[b] > 0.0) continue;
      if (std::abs(s[a]) <= 1e-12 && std::abs(s[b]) <= 1e-12) continue;
      const double denom = s[a] - s[b];
      if (std::abs(denom) < kEps) continue;
      const double t = s[a] / denom;
      if (t < -1e-12 || t > 1.0 + 1e-12) continue;
      const double u = std::min(1.0, std::max(0.0, t));
      Point3d h{p[a].x + u * (p[b].x - p[a].x), p[a].y + u * (p[b].y - p[a].y),
                p[a].z + u * (p[b].z - p[a].z)};
      if (nh < 2 && (nh == 0 || dist2(hits[0], h) > kEps)) {
        auto first = tri[a], second = tri[b];
        if (u == 0)
          second = first;
        else if (u == 1)
          first = second;
        if (first > second) std::swap(first, second);
        keys[nh] = {first, second};
        from_positive[nh] = s[a] > s[b];
        hits[nh++] = h;
      }
    }
    if (nh != 2) continue;
    if (dist2(hits[0], hits[1]) <= kEps) continue;
    std::array<std::uint32_t, 2> line;
    for (std::size_t j = 0; j < 2; ++j) {
      auto found = intersections.find(keys[j]);
      if (found == intersections.end()) {
        if (out.points.size() >= std::numeric_limits<std::uint32_t>::max())
          fail(core::Status::LimitExceeded, op, "intersection exceeds line index capacity");
        const auto index = static_cast<std::uint32_t>(out.points.size());
        out.points.push_back(hits[j]);
        found = intersections.emplace(keys[j], index).first;
      }
      line[j] = found->second;
    }
    auto canonical = line;
    if (canonical[0] > canonical[1]) std::swap(canonical[0], canonical[1]);
    if (segments.insert(canonical).second) crossed_lines.push_back({line, from_positive});
  }
  // HALCON 顶点按规范源边而非相邻面遍历排序，将此序作为模型结果发布。
  std::vector<std::uint32_t> remap(out.points.size());
  auto points = std::move(out.points);
  out.points.reserve(points.size());
  for (const auto& [edge, old] : intersections) {
    remap[old] = static_cast<std::uint32_t>(out.points.size());
    out.points.push_back(points[old]);
  }
  for (auto& line : crossed_lines) {
    line.vertices = {remap[line.vertices[0]], remap[line.vertices[1]]};
    if (line.vertices[0] > line.vertices[1]) {
      std::swap(line.vertices[0], line.vertices[1]);
      std::swap(line.from_positive[0], line.from_positive[1]);
    }
  }
  // 共享交点处，沿共同边从正半空间走向负半空间的邻接面先于另一面。
  std::stable_sort(crossed_lines.begin(), crossed_lines.end(), [](const auto& a, const auto& b) {
    if (a.vertices[0] != b.vertices[0]) return a.vertices[0] < b.vertices[0];
    return a.from_positive[0] > b.from_positive[0];
  });
  out.lines.reserve(crossed_lines.size());
  for (const auto& line : crossed_lines)
    out.lines.push_back(line.vertices);
  validate_object_model_3d(out);
  return out;
}

}  // namespace mv::reconstruction
