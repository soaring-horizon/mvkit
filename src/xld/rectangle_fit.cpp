#include "operators.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <memory_resource>
#include <numbers>

#include <core/exception.hpp>
#include <runtime/memory/scratch_arena.hpp>

namespace mv::xld {
namespace {
using core::Point2d;
using core::XldContour;

constexpr auto op = "fit_rectangle2_contour_xld";
constexpr auto pi = std::numbers::pi_v<double>;

void require(bool condition, const char* parameter, const char* message) {
  if (!condition)
    throw core::Exception(core::Status::InvalidArgument,
                          core::ErrorCode::InvalidValue, op, parameter, -1, message);
}

struct Axes {
  double cosine{1};
  double sine{};

  Point2d project(Point2d p) const {
    return {p.row * cosine - p.col * sine, p.col * cosine + p.row * sine};
  }
  Point2d unproject(Point2d p) const {
    return {p.row * cosine + p.col * sine, p.col * cosine - p.row * sine};
  }
};

Axes axes_at(double angle) { return {std::cos(angle), std::sin(angle)}; }

struct Rectangle {
  Axes axes;
  // Offset of each supporting line in the current frame: left, right, top, bottom.
  std::array<double, 4> offsets;

  std::size_t side(Point2d local) const {
    const auto vertical = local.col - offsets[0] < offsets[1] - local.col ? 0U : 1U;
    const auto horizontal = local.row - offsets[2] < offsets[3] - local.row ? 2U : 3U;
    const double dx = vertical == 0 ? offsets[0] - local.col : local.col - offsets[1];
    const double dy = horizontal == 2 ? offsets[2] - local.row : local.row - offsets[3];
    // Outside one axis the opposite segment would require crossing a corner.
    if ((dx > 0) != (dy > 0)) return dx > 0 ? vertical : horizontal;
    return std::abs(dx) < std::abs(dy) ? vertical : horizontal;
  }

  double residual(Point2d local, std::size_t side_index) const {
    return (side_index < 2 ? local.col : local.row) - offsets[side_index];
  }
};

struct Moments {
  double weight{}, x{}, y{}, xx{}, xy{}, yy{};

  void add(Point2d p, double w) {
    const double wx = w * p.col;
    const double wy = w * p.row;
    weight += w;
    x += wx;
    y += wy;
    xx += wx * p.col;
    xy += wx * p.row;
    yy += wy * p.row;
  }
};

double select_value(std::span<double> values, std::size_t index) {
  auto selected = values.begin() + index;
  std::nth_element(values.begin(), selected, values.end());
  return *selected;
}

Rectangle seed(std::span<const Point2d> points, std::span<double> scratch) {
  double cosine4 = 0, sine4 = 0;
  for (std::size_t i = 1; i < points.size(); ++i) {
    const double x = points[i].col - points[i - 1].col;
    const double y = points[i].row - points[i - 1].row;
    const double squared = x * x + y * y;
    if (squared == 0) continue;
    // The fourth angular harmonic reinforces both families of parallel edges.
    const double cosine2 = (x * x - y * y) / squared;
    const double sine2 = 2 * x * y / squared;
    const double weight = (std::min)(std::sqrt(squared), 8.0 / points.size());
    cosine4 += weight * (cosine2 * cosine2 - sine2 * sine2);
    sine4 += weight * (2 * cosine2 * sine2);
  }
  Rectangle rectangle{axes_at(std::atan2(sine4, cosine4) / 4),
                      {1e10, -1e10, 1e10, -1e10}};
  auto& offsets = rectangle.offsets;
  if (scratch.empty() || points.size() < 32) {
    for (const auto p : points) {
      const auto local = rectangle.axes.project(p);
      offsets[0] = (std::min)(offsets[0], local.col);
      offsets[1] = (std::max)(offsets[1], local.col);
      offsets[2] = (std::min)(offsets[2], local.row);
      offsets[3] = (std::max)(offsets[3], local.row);
    }
  } else {
    const std::size_t trim = points.size() / 20;
    for (std::size_t i = 0; i < points.size(); ++i)
      scratch[i] = rectangle.axes.project(points[i]).col;
    offsets[0] = select_value(scratch, trim);
    offsets[1] = select_value(scratch, points.size() - 1 - trim);
    for (std::size_t i = 0; i < points.size(); ++i)
      scratch[i] = rectangle.axes.project(points[i]).row;
    offsets[2] = select_value(scratch, trim);
    offsets[3] = select_value(scratch, points.size() - 1 - trim);
  }
  return rectangle;
}

double solve(Rectangle& rectangle, const std::array<Moments, 4>& moments) {
  double xx = 0, xy = 0, yy = 0;
  for (std::size_t side = 0; side < moments.size(); ++side) {
    const auto& m = moments[side];
    require(m.weight > 0, "Contours", "each rectangle side needs supporting points");
    const double mean_x = m.x / m.weight;
    const double mean_y = m.y / m.weight;
    // After removing each side's mean, rotating horizontal-side scatter by
    // 90 degrees makes all four terms constrain the same fitted normal.
    const double cx = m.xx - m.x * mean_x;
    const double cy = m.yy - m.y * mean_y;
    xx += side < 2 ? cx : cy;
    yy += side < 2 ? cy : cx;
    xy += (side < 2 ? 1 : -1) * (m.xy - m.x * mean_y);
  }
  require(xx + yy > 0, "Contours", "degenerate rectangle contour");
  double angle = std::atan2(-2 * xy, yy - xx) / 2;
  // Keep the side correspondence continuous while refining this seed.
  angle = std::clamp(angle, -pi / 8, pi / 8);
  const auto delta = axes_at(angle);
  const auto prev = rectangle.axes;
  rectangle.axes = {prev.cosine * delta.cosine - prev.sine * delta.sine,
                    prev.sine * delta.cosine + prev.cosine * delta.sine};
  double change = std::abs(angle);
  for (std::size_t side = 0; side < moments.size(); ++side) {
    const auto& m = moments[side];
    const auto mean = delta.project({m.y / m.weight, m.x / m.weight});
    const double offset = side < 2 ? mean.col : mean.row;
    change = (std::max)(change, std::abs(offset - rectangle.offsets[side]));
    rectangle.offsets[side] = offset;
  }
  return change;
}

void refine_robust(Rectangle& rectangle, std::span<const Point2d> points,
                   const RectangleFitOptions& options, std::span<double> scratch) {
  constexpr double epsilon = 64 * std::numeric_limits<double>::epsilon();
  for (int iteration = 0; iteration < options.iterations; ++iteration) {
    std::array<std::size_t, 5> starts{};
    for (const auto point : points)
      ++starts[rectangle.side(rectangle.axes.project(point)) + 1];
    for (std::size_t i = 1; i < starts.size(); ++i) starts[i] += starts[i - 1];
    auto next = starts;
    for (const auto point : points) {
      const auto local = rectangle.axes.project(point);
      const auto side = rectangle.side(local);
      scratch[next[side]++] = rectangle.residual(local, side);
    }
    std::array<double, 4> centers{}, limits{};
    for (std::size_t side = 0; side < centers.size(); ++side) {
      auto residuals = scratch.subspan(starts[side], starts[side + 1] - starts[side]);
      require(!residuals.empty(), "Contours", "each rectangle side needs supporting points");
      const auto middle = residuals.size() / 2;
      centers[side] = select_value(residuals, middle);
      for (auto& r : residuals) r = std::abs(r - centers[side]);
      const double scale = 1.482602218505602 * select_value(residuals, middle);
      limits[side] = (std::max)(epsilon, options.clipping_factor * scale);
    }
    std::array<Moments, 4> moments{};
    for (const auto point : points) {
      const auto local = rectangle.axes.project(point);
      const auto side = rectangle.side(local);
      const double r = std::abs(rectangle.residual(local, side) - centers[side]);
      const double limit = limits[side];
      double weight = 1;
      if (options.algorithm == RectangleFitAlgorithm::Huber) {
        if (r > limit) weight = limit / r;
      } else {
        if (r >= limit) continue;
        const double ratio = r / limit;
        const double taper = 1 - ratio * ratio;
        weight = taper * taper;
      }
      moments[side].add(local, weight);
    }
    if (solve(rectangle, moments) <= epsilon) break;
  }
}

RectangleFitResult fit(const XldContour& contour, const RectangleFitOptions& options,
                       std::pmr::memory_resource* memory) {
  const auto original = contour.points();
  require(original.size() >= 8, "Contours", "at least eight contour points required");
  const auto origin = original.front();
  double row_extent = 0, col_extent = 0, area = 0;
  Point2d previous{};
  for (const auto point : original) {
    const Point2d current{point.row - origin.row, point.col - origin.col};
    row_extent = (std::max)(row_extent, std::abs(current.row));
    col_extent = (std::max)(col_extent, std::abs(current.col));
    area += previous.row * current.col - previous.col * current.row;
    previous = current;
  }
  const double extent = (std::max)(row_extent, col_extent);
  require(extent > 0 && std::isfinite(extent), "Contours", "degenerate contour extent");
  // A nonfinite coordinate propagates through the area. Recompute in scaled
  // coordinates for exceptional magnitudes and zero-area contours.
  if (!std::isfinite(area) || area == 0) {
    area = 0;
    previous = {};
    for (const auto point : original) {
      require(std::isfinite(point.row) && std::isfinite(point.col), "Contours",
              "finite contour coordinates required");
      const Point2d current{(point.row - origin.row) / extent,
                            (point.col - origin.col) / extent};
      area += previous.row * current.col - previous.col * current.row;
      previous = current;
    }
  }

  const auto last = original.back();
  const auto closed = std::hypot(last.row - origin.row, last.col - origin.col) <=
                      options.max_closure_dist;
  const auto clip = static_cast<std::size_t>(options.clipping_end_points);
  const auto available = original.size() - static_cast<unsigned>(closed);
  require(available >= 8 && clip <= (available - 8) / 2, "Contours",
          "at least eight unclipped contour points required");
  const auto clipped = original.subspan(clip, available - 2 * clip);
  const auto count = options.max_num_points < 0 ? clipped.size() :
      (std::min)(clipped.size(), static_cast<std::size_t>(options.max_num_points));
  std::pmr::vector<Point2d> points(memory);
  points.reserve(count);
  const double step = static_cast<double>(clipped.size() - 1) / (count - 1);
  for (std::size_t i = 0; i < count; ++i) {
    const auto index = count == clipped.size() ? i :
        (std::min)(clipped.size() - 1, static_cast<std::size_t>(i * step + 0.5));
    const auto p = clipped[index];
    points.push_back({(p.row - origin.row) / extent, (p.col - origin.col) / extent});
  }

  const bool robust = options.algorithm != RectangleFitAlgorithm::Regression &&
                      options.iterations > 0;
  std::pmr::vector<double> scratch(robust ? count : 0, memory);
  auto rectangle = seed(points, scratch);
  for (int round = 0; round < 12; ++round) {
    std::array<Moments, 4> moments{};
    for (const auto point : points) {
      const auto local = rectangle.axes.project(point);
      moments[rectangle.side(local)].add(local, 1);
    }
    if (solve(rectangle, moments) <= 1e-12) break;
  }
  if (robust) refine_robust(rectangle, points, options, scratch);

  const auto& d = rectangle.offsets;
  const double half_x = (d[1] - d[0]) / 2, half_y = (d[3] - d[2]) / 2;
  constexpr double edge_epsilon = 64 * std::numeric_limits<double>::epsilon();
  require(half_x > edge_epsilon && half_y > edge_epsilon, "Contours",
          "degenerate rectangle dimensions");
  unsigned covered = 0;
  for (const auto p : points) {
    const auto local = rectangle.axes.project(p);
    const auto side = rectangle.side(local);
    const bool interior = side < 2 ?
        (local.row > d[2] + edge_epsilon && local.row < d[3] - edge_epsilon) :
        (local.col > d[0] + edge_epsilon && local.col < d[1] - edge_epsilon);
    if (interior) covered |= 1U << side;
    if (covered == 15) break;
  }
  require(covered == 15, "Contours", "each rectangle side needs an interior point");

  const auto center = rectangle.axes.unproject({(d[2] + d[3]) / 2, (d[0] + d[1]) / 2});
  double phi = -std::atan2(rectangle.axes.sine, rectangle.axes.cosine);
  if (half_y > half_x) phi += pi / 2;
  phi = std::remainder(phi, pi);
  return {std::fma(center.row, extent, origin.row),
          std::fma(center.col, extent, origin.col), phi,
          (std::max)(half_x, half_y) * extent, (std::min)(half_x, half_y) * extent,
          area >= 0 ? PointOrder::Positive : PointOrder::Negative};
}
}  // namespace

std::vector<RectangleFitResult> fit_rectangle2_contour_xld(
    const core::XldContours& contours, const RectangleFitOptions& options) {
  require(options.max_num_points == -1 || options.max_num_points >= 8,
          "MaxNumPoints", "must be -1 or at least eight points");
  std::vector<RectangleFitResult> results;
  results.reserve(contours.contour_count());
  mv::runtime::ScratchArena arena;
  for (std::size_t i = 0; i < contours.contour_count(); ++i) {
    results.push_back(fit(contours.contour(i), options, arena.resource()));
    arena.reset();
  }
  return results;
}
}  // namespace mv::xld
