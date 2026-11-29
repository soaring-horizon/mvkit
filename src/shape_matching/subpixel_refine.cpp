#include "subpixel_refine.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <utility>

#include <core/exception.hpp>
#include <core/value.hpp>

#include "coarse_search.hpp"
#include "overlap_select.hpp"
#include "score_pruning.hpp"

namespace mv::shape_matching::matcher_detail {

using mv::core::Exception;
using mv::core::Status;
using mv::core::Tuple;
using mv::core::TupleKind;
using mv::core::ValueKind;

namespace {

#if MVKIT_SHAPE_HAS_AVX2_KERNEL
void geometric_i16_bilinear_components(const Grad& g, float expected_row, float expected_col,
                                       float normal_row, float normal_col, float search_step,
                                       int span, float min_squared, float* responses,
                                       bool ignore_polarity) noexcept {
  if (const auto* packed = packed_components_data(g)) {
    simd::avx2_kernels().geometric_i16_bilinear_packed_line(
        g.gx_i16.data(), g.gy_i16.data(), packed, g.w, static_cast<float>(g.integer_scale),
        expected_row, expected_col, normal_row, normal_col, search_step, span, min_squared,
        responses, ignore_polarity);
    return;
  }
  simd::avx2_kernels().geometric_i16_bilinear_line(
      g.gx_i16.data(), g.gy_i16.data(), g.w, static_cast<float>(g.integer_scale), expected_row,
      expected_col, normal_row, normal_col, search_step, span, min_squared, responses,
      ignore_polarity);
}

simd::GeometricPeak geometric_i16_bilinear_peak17_components(const Grad& g, float expected_row,
                                                             float expected_col, float normal_row,
                                                             float normal_col, float search_step,
                                                             float min_squared,
                                                             bool ignore_polarity) noexcept {
  if (const auto* packed = packed_components_data(g))
    return simd::avx2_kernels().geometric_i16_bilinear_packed_peak17(
        g.gx_i16.data(), g.gy_i16.data(), packed, g.w, static_cast<float>(g.integer_scale),
        expected_row, expected_col, normal_row, normal_col, search_step, min_squared,
        ignore_polarity);
  return simd::avx2_kernels().geometric_i16_bilinear_peak17(
      g.gx_i16.data(), g.gy_i16.data(), g.w, static_cast<float>(g.integer_scale), expected_row,
      expected_col, normal_row, normal_col, search_step, min_squared, ignore_polarity);
}
#endif

std::string_view item_string(const Tuple& t, std::size_t i) {
  if (t.at(i).kind() != ValueKind::String) {
    throw Exception(Status::InvalidArgument, "find_shape_model",
                    "sub_pixel values must be strings");
  }
  return t.string_view(i);
}

int parse_max_deformation(std::string_view text) {
  constexpr std::string_view prefix = "max_deformation";
  if (text.size() < prefix.size() || text.substr(0, prefix.size()) != prefix) return -1;
  auto rest = text.substr(prefix.size());
  while (!rest.empty() && (rest.front() == ' ' || rest.front() == '_'))
    rest.remove_prefix(1);
  if (rest.empty()) return 0;
  int value = 0;
  for (char ch : rest) {
    if (ch < '0' || ch > '9') {
      throw Exception(Status::InvalidArgument, "find_shape_model",
                      "max_deformation must be an integer 0..32");
    }
    value = value * 10 + (ch - '0');
  }
  if (value > 32)
    throw Exception(Status::InvalidArgument, "find_shape_model",
                    "max_deformation must be in 0..32");
  return value;
}

SubPixelSpec::Mode parse_subpixel_mode(std::string_view value) {
  if (value == "none" || value == "false") return SubPixelSpec::Mode::None;
  if (value == "interpolation" || value == "true") return SubPixelSpec::Mode::Interpolation;
  if (value == "least_squares") return SubPixelSpec::Mode::LeastSquares;
  if (value == "least_squares_high") return SubPixelSpec::Mode::LeastSquaresHigh;
  if (value == "least_squares_very_high") return SubPixelSpec::Mode::LeastSquaresVeryHigh;
  throw Exception(Status::InvalidArgument, "find_shape_model",
                  "sub_pixel supports none/interpolation/least_squares[_high|_very_high]");
}

int subpixel_iterations(SubPixelSpec::Mode mode) {
  switch (mode) {
    case SubPixelSpec::Mode::Interpolation:
      return 1;
    case SubPixelSpec::Mode::LeastSquares:
      return 2;
    case SubPixelSpec::Mode::LeastSquaresHigh:
      return 3;
    case SubPixelSpec::Mode::LeastSquaresVeryHigh:
      return 4;
    case SubPixelSpec::Mode::None:
      return 0;
  }
  return 0;
}

int geometric_iterations(SubPixelSpec::Mode mode) {
  switch (mode) {
    case SubPixelSpec::Mode::LeastSquares:
      return 1;
    case SubPixelSpec::Mode::LeastSquaresHigh:
      return 2;
    case SubPixelSpec::Mode::LeastSquaresVeryHigh:
      return 3;
    default:
      return 0;
  }
}

double parabola_offset(double fm, double f0, double fp) {
  const double d = fm - 2 * f0 + fp;
  if (std::abs(d) < 1e-12) return 0;
  return std::clamp(0.5 * (fm - fp) / d, -0.5, 0.5);
}

bool solve_linear_system(double matrix[4][4], double right[4], int dimension, double solution[4]) {
  double a[4][4]{};
  double b[4]{};
  for (int r = 0; r < dimension; ++r) {
    b[r] = right[r];
    for (int c = 0; c < dimension; ++c)
      a[r][c] = matrix[r][c];
  }
  for (int pivot = 0; pivot < dimension; ++pivot) {
    int best = pivot;
    for (int row = pivot + 1; row < dimension; ++row) {
      if (std::abs(a[row][pivot]) > std::abs(a[best][pivot])) best = row;
    }
    if (std::abs(a[best][pivot]) < 1e-12) return false;
    if (best != pivot) {
      for (int column = pivot; column < dimension; ++column)
        std::swap(a[pivot][column], a[best][column]);
      std::swap(b[pivot], b[best]);
    }
    for (int row = pivot + 1; row < dimension; ++row) {
      const double factor = a[row][pivot] / a[pivot][pivot];
      for (int column = pivot; column < dimension; ++column)
        a[row][column] -= factor * a[pivot][column];
      b[row] -= factor * b[pivot];
    }
  }
  for (int row = dimension - 1; row >= 0; --row) {
    double value = b[row];
    for (int column = row + 1; column < dimension; ++column)
      value -= a[row][column] * solution[column];
    solution[row] = value / a[row][row];
  }
  return true;
}

double normalize_angle(double angle) {
  constexpr double pi = 3.14159265358979323846;
  while (angle <= -pi)
    angle += 2.0 * pi;
  while (angle > pi)
    angle -= 2.0 * pi;
  return angle;
}

MatchCandidate refine_interpolation(const Grad& g, const ShapeModel& m, std::size_t level,
                                    MatchCandidate x, double astep, double sstep, bool scaled,
                                    double scale_min, double scale_max, int max_deformation) {
  const std::span<const ShapeModelPoint> pts =
      (level == 0 && !m.refinement_points().empty())
          ? std::span<const ShapeModelPoint>{m.refinement_points()}
          : std::span<const ShapeModelPoint>{m.levels()[level].points};
  const double point_radius = m.levels()[level].radius;
  const double pyr = m.levels()[level].pyramid_scale;
  auto score = [&](double r, double c, double a, double s) {
    return score_points(g, m, pts, point_radius, pyr, r, c, a, s, 0, 0, max_deformation);
  };
  auto keep_if_better = [&](MatchCandidate cand, MatchCandidate trial) {
    trial.score = score(trial.row, trial.column, trial.angle, trial.scale);
    return trial.score + 1e-15 >= cand.score ? trial : cand;
  };

  auto sequential_fit = [&](MatchCandidate cand, double tstep, double a_step, double s_step) {
    cand.score = score(cand.row, cand.column, cand.angle, cand.scale);
    double s[3][3]{};
    for (int dr = -1; dr <= 1; ++dr) {
      for (int dc = -1; dc <= 1; ++dc) {
        s[dr + 1][dc + 1] =
            score(cand.row + dr * tstep, cand.column + dc * tstep, cand.angle, cand.scale);
      }
    }
    const double a = s[1][1];
    const double b = 0.5 * (s[2][1] - s[0][1]);
    const double c = 0.5 * (s[1][2] - s[1][0]);
    const double d = 0.5 * (s[2][1] + s[0][1]) - a;
    const double e = 0.25 * (s[2][2] - s[0][2] - s[2][0] + s[0][0]);
    const double f = 0.5 * (s[1][2] + s[1][0]) - a;
    MatchCandidate trial = cand;
    const double det = 4.0 * d * f - e * e;
    if (d < 0.0 && f < 0.0 && std::abs(det) > 1e-12) {
      trial.row += std::clamp((-2.0 * f * b + e * c) / det, -1.0, 1.0) * tstep;
      trial.column += std::clamp((-2.0 * d * c + e * b) / det, -1.0, 1.0) * tstep;
    } else {
      if (d < 0.0) trial.row += parabola_offset(s[0][1], a, s[2][1]) * tstep;
      if (f < 0.0) trial.column += parabola_offset(s[1][0], a, s[1][2]) * tstep;
    }
    cand = keep_if_better(cand, trial);

    const double f0 = cand.score;
    const double fm = score(cand.row, cand.column, cand.angle - a_step, cand.scale);
    const double fp = score(cand.row, cand.column, cand.angle + a_step, cand.scale);
    const double ad = fm - 2.0 * f0 + fp;
    if (ad < -1e-12) {
      MatchCandidate angled = cand;
      angled.angle += std::clamp(0.5 * (fm - fp) / ad, -0.5, 0.5) * a_step;
      cand = keep_if_better(cand, angled);
    }
    if (scaled && s_step > 0 && scale_max > scale_min) {
      s_step = std::min(s_step, cand.scale * .5);
      const double g0 = cand.score;
      const double gm = score(cand.row, cand.column, cand.angle, cand.scale - s_step);
      const double gp = score(cand.row, cand.column, cand.angle, cand.scale + s_step);
      const double sd = gm - 2.0 * g0 + gp;
      if (sd < -1e-12) {
        MatchCandidate scaled_c = cand;
        scaled_c.scale =
            std::clamp(cand.scale + std::clamp(0.5 * (gm - gp) / sd, -0.5, 0.5) * s_step, scale_min,
                       scale_max);
        cand = keep_if_better(cand, scaled_c);
      }
    }
    return cand;
  };

  auto joint_fit = [&](MatchCandidate cand, double tstep, double a_step) {
    cand.score = score(cand.row, cand.column, cand.angle, cand.scale);
    double f[3][3][3]{};
    for (int dr = -1; dr <= 1; ++dr) {
      for (int dc = -1; dc <= 1; ++dc) {
        for (int da = -1; da <= 1; ++da) {
          f[dr + 1][dc + 1][da + 1] = score(cand.row + dr * tstep, cand.column + dc * tstep,
                                            cand.angle + da * a_step, cand.scale);
        }
      }
    }
    auto F = [&](int dr, int dc, int da) {
      return f[dr + 1][dc + 1][da + 1];
    };
    const double f0 = F(0, 0, 0);
    double hess[4][4]{};
    double rhs[4]{};
    hess[0][0] = F(1, 0, 0) - 2.0 * f0 + F(-1, 0, 0);
    hess[1][1] = F(0, 1, 0) - 2.0 * f0 + F(0, -1, 0);
    hess[2][2] = F(0, 0, 1) - 2.0 * f0 + F(0, 0, -1);
    if (hess[0][0] >= -1e-12 || hess[1][1] >= -1e-12 || hess[2][2] >= -1e-12) return cand;
    hess[0][1] = hess[1][0] = 0.25 * (F(1, 1, 0) - F(1, -1, 0) - F(-1, 1, 0) + F(-1, -1, 0));
    hess[0][2] = hess[2][0] = 0.25 * (F(1, 0, 1) - F(1, 0, -1) - F(-1, 0, 1) + F(-1, 0, -1));
    hess[1][2] = hess[2][1] = 0.25 * (F(0, 1, 1) - F(0, 1, -1) - F(0, -1, 1) + F(0, -1, -1));
    rhs[0] = -0.5 * (F(1, 0, 0) - F(-1, 0, 0));
    rhs[1] = -0.5 * (F(0, 1, 0) - F(0, -1, 0));
    rhs[2] = -0.5 * (F(0, 0, 1) - F(0, 0, -1));
    double sol[4]{};
    if (!solve_linear_system(hess, rhs, 3, sol)) return cand;
    MatchCandidate trial = cand;
    trial.row += std::clamp(sol[0], -1.0, 1.0) * tstep;
    trial.column += std::clamp(sol[1], -1.0, 1.0) * tstep;
    trial.angle += std::clamp(sol[2], -1.0, 1.0) * a_step;
    trial.score = score(trial.row, trial.column, trial.angle, trial.scale);
    return trial.score + 1e-15 >= f0 ? trial : cand;
  };

  x.score = score(x.row, x.column, x.angle, x.scale);
  x = sequential_fit(x, 1.0, astep, sstep);
  x = joint_fit(x, 1.0, astep);
  x = sequential_fit(x, 0.5, 0.5 * astep, 0.5 * sstep);
  x = joint_fit(x, 0.5, 0.5 * astep);
  x = sequential_fit(x, 0.25, 0.25 * astep, 0.25 * sstep);
  x = joint_fit(x, 0.25, 0.25 * astep);
  x.score = score(x.row, x.column, x.angle, x.scale);
  return x;
}

MatchCandidate refine_least_squares(const Grad& g, const ShapeModel& m, std::size_t level,
                                    MatchCandidate result,
                                    std::span<const ShapeModelPoint> features,
                                    double feature_radius, int iterations, double angle_step,
                                    double scale_step, double scale_min, double scale_max,
                                    int max_deformation) {
  double translation_step = 0.75;
  double rotation_step = std::max(angle_step * 0.75, 0.0005);
#if MVKIT_SHAPE_HAS_AVX2_KERNEL
  const bool avx_score = simd::cpu_has_avx2() && g.has_integer_components() &&

                         max_deformation == 0 && !m.border_shape_models() && !features.empty();
#else
  const bool avx_score = false;
#endif
  std::shared_ptr<const PreparedPointSoA> feature_soa;
  std::span<const float> prow, pcol, pnr, pnc;
  if (avx_score) {
    feature_soa = prepared_point_soa(m, level, true);
    prow = feature_soa->row;
    pcol = feature_soa->column;
    pnr = feature_soa->nr;
    pnc = feature_soa->nc;
  }
  const float min_mag_sq = static_cast<float>(m.min_contrast() * m.min_contrast());
  auto score_candidate = [&](const MatchCandidate& candidate) {
#if MVKIT_SHAPE_HAS_AVX2_KERNEL
    if (avx_score) {
      const double margin = std::abs(candidate.scale) * feature_radius + 1.0;
      if (candidate.row >= margin && candidate.column >= margin &&
          candidate.row + margin < static_cast<double>(g.h) &&
          candidate.column + margin < static_cast<double>(g.w)) {
        return score_i16_nearest_components(
            g, min_mag_sq, prow.data(), pcol.data(), pnr.data(), pnc.data(), prow.size(),
            static_cast<float>(candidate.row), static_cast<float>(candidate.column),
            static_cast<float>(std::cos(candidate.angle)),
            static_cast<float>(std::sin(candidate.angle)), static_cast<float>(candidate.scale),
            0.0F, 0.0F, static_cast<int>(m.metric()));
      }
    }
#endif
    return score_points(g, m, features, feature_radius, 1.0, candidate.row, candidate.column,
                        candidate.angle, candidate.scale, 0, 0, max_deformation);
  };
  for (int iteration = 0; iteration < iterations; ++iteration) {
    const MatchCandidate iteration_start = result;
    const bool use_scale = scale_step > 0.0 && scale_max > scale_min;
    const int dimension = use_scale ? 4 : 3;
    const double steps[4] = {translation_step, translation_step, rotation_step,
                             use_scale ? scale_step : 1.0};
    auto displaced = [&](int axis, double delta) {
      MatchCandidate candidate = result;
      if (axis == 0)
        candidate.row += delta;
      else if (axis == 1)
        candidate.column += delta;
      else if (axis == 2)
        candidate.angle += delta;
      else
        candidate.scale = std::clamp(candidate.scale + delta, scale_min, scale_max);
      return candidate;
    };
    const double center = result.score;
    double gradient_vector[4]{};
    double hessian[4][4]{};
    double minus_scores[4]{};
    double plus_scores[4]{};
    for (int axis = 0; axis < dimension; ++axis) {
      const double minus = score_candidate(displaced(axis, -steps[axis]));
      const double plus = score_candidate(displaced(axis, steps[axis]));
      minus_scores[axis] = minus;
      plus_scores[axis] = plus;
      gradient_vector[axis] = (plus - minus) / (2.0 * steps[axis]);
      hessian[axis][axis] = (plus - 2.0 * center + minus) / (steps[axis] * steps[axis]);
    }
    // 金字塔细化后平移/旋转/尺度已近最优；对角二次拟合复用中心一维样本，
    // 省每刚性迭代十二次完整轮廓评分，后续几何正规方程仍求剩余耦合。
    double right[4]{};
    for (int axis = 0; axis < dimension; ++axis)
      right[axis] = -gradient_vector[axis];
    double update[4]{};
    bool solved = solve_linear_system(hessian, right, dimension, update);
    if (solved) {
      for (int axis = 0; axis < dimension; ++axis)
        update[axis] = std::clamp(update[axis], -steps[axis] * 1.5, steps[axis] * 1.5);
      bool improved = false;
      for (double factor : {1.0, 0.5, 0.25}) {
        MatchCandidate trial = result;
        trial.row += factor * update[0];
        trial.column += factor * update[1];
        trial.angle = normalize_angle(trial.angle + factor * update[2]);
        if (use_scale)
          trial.scale = std::clamp(trial.scale + factor * update[3], scale_min, scale_max);
        trial.score = score_candidate(trial);
        if (trial.score > center) {
          result = trial;
          improved = true;
          break;
        }
      }
      if (!improved) solved = false;
    }
    if (!solved) {
      result.row += parabola_offset(minus_scores[0], center, plus_scores[0]) * steps[0];
      result.column += parabola_offset(minus_scores[1], center, plus_scores[1]) * steps[1];
      result.angle = normalize_angle(
          result.angle + parabola_offset(minus_scores[2], center, plus_scores[2]) * steps[2]);
      if (use_scale) {
        result.scale = std::clamp(
            result.scale + parabola_offset(minus_scores[3], center, plus_scores[3]) * steps[3],
            scale_min, scale_max);
      }
      result.score = score_candidate(result);
    }
    translation_step *= 0.65;
    rotation_step *= 0.65;
    scale_step *= 0.65;
    const double translation_change =
        std::hypot(result.row - iteration_start.row, result.column - iteration_start.column);
    const double angle_change = std::abs(normalize_angle(result.angle - iteration_start.angle));
    const double scale_change = std::abs(result.scale - iteration_start.scale);
    if (translation_change < 0.05 && angle_change < 0.0005 && scale_change < 0.002) break;
  }
  return result;
}

MatchCandidate refine_geometric(const Grad& g, const ShapeModel& m, MatchCandidate result,
                                std::span<const ShapeModelPoint> features, double feature_radius,
                                int iterations, double search_limit, double scale_min,
                                double scale_max, int max_deformation) {
  const bool use_scale = scale_max > scale_min + 1e-12;
  const int dimension = use_scale ? 4 : 3;
  search_limit = std::max(search_limit, static_cast<double>(max_deformation) + 1.0);
  constexpr double search_step = 0.25;
  const int span = static_cast<int>(std::lround(search_limit / search_step));
#if MVKIT_SHAPE_HAS_AVX2_KERNEL
  const bool avx_geo_hw = simd::cpu_has_avx2() && g.has_integer_components() && !m.is_xld_model() &&
                          span >= 0 && 2 * span + 1 <= 64;
#else
  const bool avx_geo_hw = false;
#endif
  for (int iteration = 0; iteration < iterations; ++iteration) {
    double normal_matrix[4][4]{};
    double right[4]{};
    int used = 0;
    const double ca = std::cos(result.angle);
    const double sa = std::sin(result.angle);
    const double interior_margin = std::abs(result.scale) * feature_radius + search_limit + 1.0;
    const bool interior = result.row >= interior_margin && result.column >= interior_margin &&
                          result.row + interior_margin < static_cast<double>(g.h) &&
                          result.column + interior_margin < static_cast<double>(g.w);
    const std::size_t feature_stride = iterations == 1 ? 2u : 1u;
#if MVKIT_SHAPE_HAS_AVX2_KERNEL
    float peak_left[8], peak_center[8], peak_right[8];
    int peak_index[8];
    double cached_offset_row[8], cached_offset_col[8], cached_nr[8], cached_nc[8], cached_base[8],
        cached_step[8];
    int cached_span[8];
    bool batch_ready = false;
    const bool xld_batch = m.is_xld_model() && simd::cpu_has_avx2() && g.has_integer_components() &&
                           feature_stride == 1;
#endif
    for (std::size_t feature_index = 0; feature_index < features.size();
         feature_index += feature_stride) {
#if MVKIT_SHAPE_HAS_AVX2_KERNEL
      if (xld_batch && feature_index % 8 == 0) {
        float er[8], ec[8], nr[8], nc[8], base[8], step[8];
        int spans[8], maximum_span = 0;
        batch_ready = true;
        for (std::size_t lane = 0; lane < 8; ++lane) {
          const auto& p = features[std::min(feature_index + lane, features.size() - 1)];
          cached_offset_row[lane] = result.scale * (-sa * p.column + ca * p.row);
          cached_offset_col[lane] = result.scale * (ca * p.column + sa * p.row);
          const double r = result.row + cached_offset_row[lane];
          const double c = result.column + cached_offset_col[lane];
          const double nrow = -sa * p.normal_column + ca * p.normal_row,
                       ncol = ca * p.normal_column + sa * p.normal_row;
          const bool row_axis = std::abs(nrow) >= std::abs(ncol);
          const double axis = row_axis ? nrow : ncol, coordinate = row_axis ? r : c;
          const double increment = 1 / std::abs(axis),
                       shift = (std::round(coordinate) - coordinate) / axis;
          cached_nr[lane] = nrow;
          cached_nc[lane] = ncol;
          cached_base[lane] = shift;
          cached_step[lane] = increment;
          spans[lane] = static_cast<int>(std::ceil(search_limit / increment));
          cached_span[lane] = spans[lane];
          maximum_span = std::max(maximum_span, spans[lane]);
          const double reach = std::abs(shift) + spans[lane] * increment;
          // Float gather 要求真实邻居，补齐 lane 也如此。
          batch_ready = batch_ready && r - reach * std::abs(nrow) >= 1 &&
                        c - reach * std::abs(ncol) >= 1 && r + reach * std::abs(nrow) < g.h - 2 &&
                        c + reach * std::abs(ncol) < g.w - 2;
          er[lane] = static_cast<float>(r);
          ec[lane] = static_cast<float>(c);
          nr[lane] = static_cast<float>(nrow);
          nc[lane] = static_cast<float>(ncol);
          base[lane] = static_cast<float>(shift);
          step[lane] = static_cast<float>(increment);
        }
        if (batch_ready)
          simd::avx2_kernels().xld_geometric_i16_peaks(
              g.gx_i16.data(), g.gy_i16.data(), g.w, static_cast<float>(g.integer_scale), er, ec,
              nr, nc, base, step, spans, maximum_span,
              static_cast<float>(m.min_contrast() * m.min_contrast()),
              m.metric() != ShapeMetric::UsePolarity, peak_left, peak_center, peak_right,
              peak_index);
      }
#endif
      const auto& feature = features[feature_index];
      double offset_row = result.scale * (-sa * feature.column + ca * feature.row);
      double offset_col = result.scale * (ca * feature.column + sa * feature.row);
#if MVKIT_SHAPE_HAS_AVX2_KERNEL
      if (xld_batch) {
        offset_row = cached_offset_row[feature_index % 8];
        offset_col = cached_offset_col[feature_index % 8];
      }
#endif
      const double expected_row = result.row + offset_row;
      const double expected_col = result.column + offset_col;
      double normal_row = -sa * feature.normal_column + ca * feature.normal_row;
      double normal_col = ca * feature.normal_column + sa * feature.normal_row;
#if MVKIT_SHAPE_HAS_AVX2_KERNEL
      if (xld_batch) {
        normal_row = cached_nr[feature_index % 8];
        normal_col = cached_nc[feature_index % 8];
      }
#endif
      auto response = [&](double distance) {
        double gx, gy;
        const double row = expected_row + distance * normal_row;
        const double column = expected_col + distance * normal_col;
        const bool sampled =
            interior ? (sample_components_interior(g, row, column, &gx, &gy, true), true)
                     : sample_components(g, row, column, &gx, &gy, true);
        if (!sampled) return 0.0;
        const double magnitude_squared = gx * gx + gy * gy;
        const double min_contrast_squared = m.min_contrast() * m.min_contrast();
        if (magnitude_squared < min_contrast_squared) return 0.0;
        const double magnitude = std::sqrt(magnitude_squared);
        const double orientation = (normal_row * gy + normal_col * gx) / std::max(1e-12, magnitude);
        const double aligned = m.metric() == ShapeMetric::UsePolarity ? std::max(0.0, orientation)
                                                                      : std::abs(orientation);
        return magnitude * aligned * aligned;
      };
      const bool avx_geo = avx_geo_hw && interior;
#if MVKIT_SHAPE_HAS_AVX2_KERNEL
      const bool fused_peak17 = avx_geo && iterations == 1 && span == 8 && search_limit == 2.0;
      float avx_responses[64];
      if (avx_geo && !fused_peak17) {
        geometric_i16_bilinear_components(
            g, static_cast<float>(expected_row), static_cast<float>(expected_col),
            static_cast<float>(normal_row), static_cast<float>(normal_col),
            static_cast<float>(search_step), span,
            static_cast<float>(m.min_contrast() * m.min_contrast()), avx_responses,
            m.metric() != ShapeMetric::UsePolarity);
      }
#endif
      int best_index = 0;
      double best_response = 0.0;
      double best_left = 0.0;
      double best_right = 0.0;
      double previous_response = 0.0;
      const double axis = std::abs(normal_row) >= std::abs(normal_col) ? normal_row : normal_col;
      const double coordinate =
          std::abs(normal_row) >= std::abs(normal_col) ? expected_row : expected_col;
      double peak_step = search_step, peak_base = 0;
      int peak_span = span;
#if MVKIT_SHAPE_HAS_AVX2_KERNEL
      if (xld_batch) {
        peak_step = cached_step[feature_index % 8];
        peak_base = cached_base[feature_index % 8];
        peak_span = cached_span[feature_index % 8];
      } else
#endif
          if (m.is_xld_model()) {
        peak_step = 1 / std::abs(axis);
        peak_base = (std::round(coordinate) - coordinate) / axis;
        peak_span = static_cast<int>(std::ceil(search_limit / peak_step));
      }
#if MVKIT_SHAPE_HAS_AVX2_KERNEL
      if (xld_batch && batch_ready) {
        const auto lane = feature_index % 8;
        best_index = peak_index[lane];
        best_response = peak_center[lane];
        best_left = peak_left[lane];
        best_right = peak_right[lane];
      } else if (avx_geo && span == 8) {
        const auto peak =
            fused_peak17 ? geometric_i16_bilinear_peak17_components(
                               g, static_cast<float>(expected_row),
                               static_cast<float>(expected_col), static_cast<float>(normal_row),
                               static_cast<float>(normal_col), static_cast<float>(search_step),
                               static_cast<float>(m.min_contrast() * m.min_contrast()),
                               m.metric() != ShapeMetric::UsePolarity)
                         : simd::avx2_kernels().geometric_response_peak(avx_responses, span);
        best_index = peak.index;
        best_response = peak.center;
        best_left = peak.left;
        best_right = peak.right;
      } else
#endif
        for (int index = -peak_span; index <= peak_span; ++index) {
          const double value =
#if MVKIT_SHAPE_HAS_AVX2_KERNEL
              avx_geo ? static_cast<double>(avx_responses[index + span]) :
#endif
                      response(peak_base + index * peak_step);
          if (index == best_index + 1) best_right = value;
          if (value > best_response) {
            best_response = value;
            best_index = index;
            best_left = previous_response;
            best_right = 0.0;
          }
          previous_response = value;
        }
      if (best_response <= 0.0 || best_index == -peak_span || best_index == peak_span) continue;
      double residual =
          (best_index + parabola_offset(best_left, best_response, best_right)) * peak_step +
          peak_base;
      if (m.is_xld_model()) {
        // 双线性响应峰受像素格限制，改用主法向轴的三个独立像素样本拟合。
        if (best_left > 0 && best_right > 0) {
          residual =
              peak_base +
              peak_step * (best_index + parabola_offset(std::log(best_left / best_response), 0,
                                                        std::log(best_right / best_response)));
        }
        if (std::abs(residual) > search_limit) continue;
      }
      double jacobian[4] = {normal_row, normal_col,
                            normal_row * (-offset_col) + normal_col * offset_row, 0.0};
      if (use_scale && result.scale > 1e-12) {
        jacobian[3] =
            normal_row * (offset_row / result.scale) + normal_col * (offset_col / result.scale);
      }
      const double weight = std::clamp(best_response / 1020.0, 0.05, 1.0);
      for (int row = 0; row < dimension; ++row) {
        right[row] += weight * jacobian[row] * residual;
        for (int column = 0; column < dimension; ++column) {
          normal_matrix[row][column] += weight * jacobian[row] * jacobian[column];
        }
      }
      ++used;
    }
    if (used < 12) break;
    for (int axis = 0; axis < dimension; ++axis) {
      normal_matrix[axis][axis] += 1e-4 * std::max(1.0, normal_matrix[axis][axis]);
    }
    double update[4]{};
    if (!solve_linear_system(normal_matrix, right, dimension, update)) break;
    result.row += std::clamp(update[0], -0.6, 0.6);
    result.column += std::clamp(update[1], -0.6, 0.6);
    result.angle = normalize_angle(result.angle + std::clamp(update[2], -0.05, 0.05));
    if (use_scale)
      result.scale =
          std::clamp(result.scale + std::clamp(update[3], -0.05, 0.05), scale_min, scale_max);
    if (m.is_xld_model() && std::hypot(update[0], update[1]) < .002 &&
        std::abs(update[2]) < .0001 && (!use_scale || std::abs(update[3]) < .0001))
      break;
  }
  return result;
}

}  // namespace

SubPixelSpec parse_sub_pixel(const Tuple& t) {
  SubPixelSpec spec;
  if (t.empty()) return spec;
  if (t.kind() != TupleKind::String && t.kind() != TupleKind::Mixed) {
    throw Exception(Status::InvalidArgument, "find_shape_model", "sub_pixel must be strings");
  }
  for (std::size_t i = 0; i < t.size(); ++i) {
    const auto text = item_string(t, i);
    if (const int deformation = parse_max_deformation(text); deformation >= 0) {
      spec.max_deformation = deformation;
      continue;
    }
    spec.mode = parse_subpixel_mode(text);
  }
  return spec;
}

MatchCandidate apply_halcon_affine(MatchCandidate candidate) {
  const double cosine = std::cos(candidate.angle);
  const double sine = -std::sin(candidate.angle);
  candidate.row = candidate.row + 0.5 - 0.5 * candidate.scale * (sine + cosine);
  candidate.column = candidate.column + 0.5 - 0.5 * candidate.scale * (cosine - sine);
  candidate.angle = normalize_angle(candidate.angle);
  return candidate;
}

MatchCandidate refine_subpixel(const Grad& g, const ShapeModel& m, std::size_t level,
                               MatchCandidate x, SubPixelSpec spec, double astep, double sstep,
                               bool scaled, double search_smin, double search_smax) {
  if (spec.mode == SubPixelSpec::Mode::None) return x;
  const double scale_min = scaled ? search_smin : 1.0;
  const double scale_max = scaled ? search_smax : 1.0;
  if (spec.mode == SubPixelSpec::Mode::Interpolation) {
    return refine_interpolation(g, m, level, x, astep, sstep, scaled, scale_min, scale_max,
                                spec.max_deformation);
  }
  const std::span<const ShapeModelPoint> features =
      (level == 0 && !m.refinement_points().empty())
          ? std::span<const ShapeModelPoint>{m.refinement_points()}
          : std::span<const ShapeModelPoint>{m.levels()[level].points};
  const double feature_radius = m.levels()[level].radius;
  if (!m.is_xld_model())
    x = refine_least_squares(g, m, level, x, features, feature_radius,
                             subpixel_iterations(spec.mode), astep, scaled ? sstep : 0.0, scale_min,
                             scale_max, spec.max_deformation);
  const int geo = m.is_xld_model() ? std::max(3, geometric_iterations(spec.mode))
                                   : geometric_iterations(spec.mode);
  if (geo > 0) {
    const double geometric_search_limit =
        spec.mode == SubPixelSpec::Mode::LeastSquares
            ? 2.0
            : (spec.mode == SubPixelSpec::Mode::LeastSquaresHigh ? 4.0 : 6.0);
    x = refine_geometric(g, m, x, features, feature_radius, geo, geometric_search_limit, scale_min,
                         scale_max, spec.max_deformation);
  }
  return x;
}

ShapeFinalScorer::ShapeFinalScorer(const Grad& grad, const ShapeModel& model, std::size_t level,
                                   int max_deformation)
    : grad_(grad), model_(model), level_(level), max_deformation_(max_deformation) {
#if MVKIT_SHAPE_HAS_AVX2_KERNEL
  const auto& features = model.levels()[level];
  const bool use_avx = simd::cpu_has_avx2() && grad.has_integer_components() &&
                       max_deformation == 0 && !model.border_shape_models() &&
                       !features.points.empty();
  points_ = use_avx ? prepared_point_soa(model, level) : nullptr;
  divisor_ = features.pyramid_scale;
  const double contrast = model.min_contrast() / std::max(1.0, divisor_);
  minimum_gradient_ = static_cast<float>(contrast * contrast);
  radius_ = features.radius;
#endif
}

double ShapeFinalScorer::operator()(const MatchCandidate& pose, bool bilinear) const {
#if MVKIT_SHAPE_HAS_AVX2_KERNEL
  if (points_) {
    const double row = pose.row / divisor_, column = pose.column / divisor_;
    const double margin = std::abs(pose.scale) * radius_ + 1.0;
    if (row >= margin && column >= margin && row + margin < static_cast<double>(grad_.h) &&
        column + margin < static_cast<double>(grad_.w)) {
      const auto ca = static_cast<float>(std::cos(pose.angle));
      const auto sa = static_cast<float>(std::sin(pose.angle));
      const auto score = bilinear ? score_i16_bilinear_components : score_i16_nearest_components;
      return score(grad_, minimum_gradient_, points_->row.data(), points_->column.data(),
                   points_->nr.data(), points_->nc.data(), points_->row.size(),
                   static_cast<float>(row), static_cast<float>(column), ca, sa,
                   static_cast<float>(pose.scale), 0.0F, 0.0F, static_cast<int>(model_.metric()));
    }
  }
#endif
  return score_pose_level(grad_, model_, level_, pose.row, pose.column, pose.angle, pose.scale, 0,
                          0, max_deformation_, bilinear);
}

bool refine_shape_candidate(const Grad& grad, const ShapeModel& model, std::size_t level,
                            const SubPixelSpec& spec, double scale_min, double scale_max,
                            bool scaled, double min_score, const mv::core::Region* domain,
                            const ShapeFinalScorer& score, MatchCandidate& pose) {
  const double divisor = std::max(1.0, model.levels()[level].pyramid_scale);
  const double angle_step = model.angle_step() * divisor;
  const double scale_step = model.scale_step() * divisor;
  if (spec.mode == SubPixelSpec::Mode::Interpolation) {
    MatchCandidate best = pose;
    for (int dr = -1; dr <= 1; ++dr) {
      for (int dc = -1; dc <= 1; ++dc) {
        for (int da = -1; da <= 1; ++da) {
          for (int ds = scaled ? -1 : 0; ds <= (scaled ? 1 : 0); ++ds) {
            auto trial = pose;
            trial.row += dr;
            trial.column += dc;
            trial.angle += da * angle_step;
            if (scaled)
              trial.scale = std::clamp(trial.scale + ds * scale_step, scale_min, scale_max);
            if (!origin_inside(domain, trial)) continue;
            trial.score = score(trial, true);
            if (trial.score > best.score) best = trial;
          }
        }
      }
    }
    pose = best;
  }
  const auto refined = refine_subpixel(grad, model, level, pose, spec, angle_step, scale_step,
                                       scaled, scale_min, scale_max);
  if (origin_inside(domain, refined))
    pose = refined;
  else if (!origin_inside(domain, pose))
    return false;
  if (spec.mode != SubPixelSpec::Mode::None) pose.score = score(pose, false);
  return std::isfinite(pose.score) && pose.score >= min_score;
}

}  // namespace mv::shape_matching::matcher_detail
