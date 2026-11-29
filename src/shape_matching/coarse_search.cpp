#include "coarse_search.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <memory_resource>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include <core/exception.hpp>
#include <imageproc/execution_context.hpp>
#include <runtime/env.hpp>
#include <runtime/execution/execution_context.hpp>
#include <runtime/memory/scratch_arena.hpp>

#include "overlap_select.hpp"
#include "score_pruning.hpp"
#include "trial_sort.hpp"

namespace mv::shape_matching::matcher_detail {

using mv::core::Exception;
using mv::core::Image;
using mv::core::Status;

#if MVKIT_SHAPE_HAS_AVX2_KERNEL
double score_i16_nearest_components(const Grad& g, float min_mag_squared, const float* prow,
                                    const float* pcol, const float* pnr, const float* pnc,
                                    std::size_t n, float row, float col, float ca, float sa,
                                    float scale, float greediness, float reject_below,
                                    int metric) noexcept {
  if (const auto* packed = packed_components_data(g))
    return simd::avx2_kernels().score_i16_nearest_packed_use_polarity(
        g.gx_i16.data(), g.gy_i16.data(), packed, inverse_magnitude_data(g), g.w,
        static_cast<float>(g.integer_scale), min_mag_squared, prow, pcol, pnr, pnc, n, row, col, ca,
        sa, scale, greediness, reject_below, metric);
  if (const auto* inverse = inverse_magnitude_data(g))
    return simd::avx2_kernels().score_i16_nearest_cached_use_polarity(
        g.gx_i16.data(), g.gy_i16.data(), inverse, g.w, static_cast<float>(g.integer_scale),
        min_mag_squared, prow, pcol, pnr, pnc, n, row, col, ca, sa, scale, greediness, reject_below,
        metric);
  return simd::avx2_kernels().score_i16_nearest_use_polarity(
      g.gx_i16.data(), g.gy_i16.data(), g.w, static_cast<float>(g.integer_scale), min_mag_squared,
      prow, pcol, pnr, pnc, n, row, col, ca, sa, scale, greediness, reject_below, metric);
}

double score_i16_pre_rotated_components(const Grad& g, float min_mag_squared, const float* off_r,
                                        const float* off_c, const float* nr, const float* nc,
                                        std::size_t n, float row, float col, float greediness,
                                        float reject_below, int metric) noexcept {
  if (const auto* packed = packed_components_data(g))
    return simd::avx2_kernels().score_i16_pre_rotated_packed_use_polarity(
        g.gx_i16.data(), g.gy_i16.data(), packed, inverse_magnitude_data(g), g.w,
        static_cast<float>(g.integer_scale), min_mag_squared, off_r, off_c, nr, nc, n, row, col,
        greediness, reject_below, metric);
  if (const auto* inverse = inverse_magnitude_data(g))
    return simd::avx2_kernels().score_i16_pre_rotated_cached_use_polarity(
        g.gx_i16.data(), g.gy_i16.data(), inverse, g.w, static_cast<float>(g.integer_scale),
        min_mag_squared, off_r, off_c, nr, nc, n, row, col, greediness, reject_below, metric);
  return simd::avx2_kernels().score_i16_pre_rotated_use_polarity(
      g.gx_i16.data(), g.gy_i16.data(), g.w, static_cast<float>(g.integer_scale), min_mag_squared,
      off_r, off_c, nr, nc, n, row, col, greediness, reject_below, metric);
}

double score_i16_bilinear_components(const Grad& g, float min_mag_squared, const float* prow,
                                     const float* pcol, const float* pnr, const float* pnc,
                                     std::size_t n, float row, float col, float ca, float sa,
                                     float scale, float greediness, float reject_below,
                                     int metric) noexcept {
  if (const auto* packed = packed_components_data(g))
    return simd::avx2_kernels().score_i16_bilinear_packed_use_polarity(
        g.gx_i16.data(), g.gy_i16.data(), packed, g.w, static_cast<float>(g.integer_scale),
        min_mag_squared, prow, pcol, pnr, pnc, n, row, col, ca, sa, scale, greediness, reject_below,
        metric);
  return simd::avx2_kernels().score_i16_bilinear_use_polarity(
      g.gx_i16.data(), g.gy_i16.data(), g.w, static_cast<float>(g.integer_scale), min_mag_squared,
      prow, pcol, pnr, pnc, n, row, col, ca, sa, scale, greediness, reject_below, metric);
}
#endif

namespace {

#if MVKIT_SHAPE_HAS_SSE2
// 相邻候选中心在单位梯度图上是连续 float，用未对齐 load 代替 setr 插入。
inline __m128 load2_unit_ps(const float* __restrict values) {
  return _mm_castpd_ps(_mm_loadu_pd(reinterpret_cast<const double*>(values)));
}
#endif

int live_lane_count(int mask, int lanes) noexcept {
  int count = 0;
  for (int lane = 0; lane < lanes; ++lane)
    count += (mask >> lane) & 1;
  return count;
}

// 高分搜索可要求两个显著锚点；遮挡/小模型仍只需一次命中，保持 GreedySearchFindsInstance 行为。
int min_anchor_hits_for_search(double min_score, std::size_t anchor_count,
                               std::size_t point_count) noexcept {
  return (min_score >= 0.5 && anchor_count >= 4 && point_count >= 16) ? 2 : 1;
}

constexpr int kUnitQuant = 127;
constexpr int kUnitQuantSq = kUnitQuant * kUnitQuant;
constexpr int kEvidenceDotThr = 15322;  // 0.95 * 127 * 127

std::int8_t quantize_unit_normal(float value) noexcept {
  const int quantized = static_cast<int>(std::lround(static_cast<double>(value) * kUnitQuant));
  if (quantized > kUnitQuant) return static_cast<std::int8_t>(kUnitQuant);
  if (quantized < -kUnitQuant) return static_cast<std::int8_t>(-kUnitQuant);
  return static_cast<std::int8_t>(quantized);
}

void quantize_unit_maps(const float* __restrict nx, const float* __restrict ny,
                        std::int8_t* __restrict qnx, std::int8_t* __restrict qny,
                        std::size_t count) noexcept {
  std::size_t i = 0;
#if MVKIT_SHAPE_HAS_SSE2
  // lround(x) 半值远离 0：先乘 127，再按符号加 ±0.5 后截断。
  const __m128 scale = _mm_set1_ps(static_cast<float>(kUnitQuant));
  const __m128 half = _mm_set1_ps(0.5F);
  const __m128 sign_bit = _mm_set1_ps(-0.0F);
  auto quant16 = [&](const float* __restrict src, std::int8_t* __restrict dst) {
    auto quant4 = [&](const float* __restrict values) {
      const __m128 mag = _mm_mul_ps(_mm_loadu_ps(values), scale);
      const __m128 bias = _mm_or_ps(half, _mm_and_ps(mag, sign_bit));
      return _mm_cvttps_epi32(_mm_add_ps(mag, bias));
    };
    const __m128i packed = _mm_packs_epi16(_mm_packs_epi32(quant4(src), quant4(src + 4)),
                                           _mm_packs_epi32(quant4(src + 8), quant4(src + 12)));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(dst), packed);
  };
  for (; i + 16 <= count; i += 16) {
    quant16(nx + i, qnx + i);
    quant16(ny + i, qny + i);
  }
#endif
  for (; i < count; ++i) {
    qnx[i] = quantize_unit_normal(nx[i]);
    qny[i] = quantize_unit_normal(ny[i]);
  }
}

int i8_dot(std::int8_t ny, std::int8_t nx, std::int8_t n_row, std::int8_t n_col,
           bool use_polarity) noexcept {
  int dot = static_cast<int>(ny) * n_row + static_cast<int>(nx) * n_col;
  if (!use_polarity && dot < 0) dot = -dot;
  return dot;
}

template <int kLanes>
int i8_group_evidence_mask(const std::int8_t* __restrict qnx, const std::int8_t* __restrict qny,
                           std::span<const DiscreteShapePoint> anchors,
                           std::size_t first_center_index, int min_hits, int threshold,
                           bool use_polarity) noexcept {
  const int need = min_hits < 1 ? 1 : min_hits;
  const auto base = static_cast<std::ptrdiff_t>(first_center_index);
  const int n_anchors = static_cast<int>(anchors.size());
  int mask = 0;
  for (int lane = 0; lane < kLanes; ++lane) {
    int hits = 0;
    for (int a = 0; a < n_anchors; ++a) {
      const auto& anchor = anchors[static_cast<std::size_t>(a)];
      const auto index = static_cast<std::size_t>(base + anchor.image_offset + lane);
      if (i8_dot(qny[index], qnx[index], anchor.qn_row, anchor.qn_col, use_polarity) > threshold)
        ++hits;
      if (hits >= need) {
        mask |= 1 << lane;
        break;
      }
      if (hits + (n_anchors - a - 1) < need) break;
    }
  }
  return mask;
}

int i8_group_evidence_mask_offsets(const std::int8_t* __restrict qnx,
                                   const std::int8_t* __restrict qny,
                                   const std::ptrdiff_t* __restrict offsets,
                                   const std::int8_t* __restrict n_row,
                                   const std::int8_t* __restrict n_col, std::size_t anchor_count,
                                   std::size_t first_center_index, int lanes, int min_hits,
                                   int threshold, bool use_polarity) noexcept {
  const int need = min_hits < 1 ? 1 : min_hits;
  const auto base = static_cast<std::ptrdiff_t>(first_center_index);
  const int n_anchors = static_cast<int>(anchor_count);
  int mask = 0;
  for (int lane = 0; lane < lanes; ++lane) {
    int hits = 0;
    for (int a = 0; a < n_anchors; ++a) {
      const auto index =
          static_cast<std::size_t>(base + offsets[static_cast<std::size_t>(a)] + lane);
      if (i8_dot(qny[index], qnx[index], n_row[a], n_col[a], use_polarity) > threshold) ++hits;
      if (hits >= need) {
        mask |= 1 << lane;
        break;
      }
      if (hits + (n_anchors - a - 1) < need) break;
    }
  }
  return mask;
}

double score_discrete_unit_points(const UnitGrad& g, const ShapeModel& model,
                                  std::span<const DiscreteShapePoint> points,
                                  std::size_t center_index, double greediness,
                                  double reject_below) {
  const double n = static_cast<double>(points.size());
  if (n <= 0) return 0;
  double pos = 0;
  double neg = 0;
  const bool ignore_local_polarity = model.metric() == ShapeMetric::IgnoreLocalPolarity;
  const bool ignore_global_polarity = model.metric() == ShapeMetric::IgnoreGlobalPolarity;
  const auto base = static_cast<std::ptrdiff_t>(center_index);
  const auto accumulate = [&](const DiscreteShapePoint& point) {
    const auto index = static_cast<std::size_t>(base + point.image_offset);
    const double dot = point.normal_row * g.ny[index] + point.normal_column * g.nx[index];
    if (ignore_local_polarity) {
      pos += std::abs(dot);
    } else {
      pos += std::max(0.0, dot);
      if (ignore_global_polarity) neg += std::max(0.0, -dot);
    }
  };
  const auto current_score = [&] {
    return ignore_global_polarity ? std::max(pos, neg) : pos;
  };
  // 初始证据窗使用保守 remaining=1 界。
  const std::size_t greedy_begin =
      greediness > 0 && reject_below > 0
          ? static_cast<std::size_t>(greedy_prefix(n, greediness, reject_below))
          : points.size();
  const std::size_t prefix = std::min(greedy_begin, points.size());
  std::size_t done = 0;
  for (; done < prefix; ++done) {
    accumulate(points[done]);
    if (reject_below > 0 &&
        current_score() + (n - static_cast<double>(done + 1)) < reject_below * n)
      return 0;
  }
  for (; done < points.size(); ++done) {
    accumulate(points[done]);
    if (reject_below <= 0) continue;
    const double remaining = n - static_cast<double>(done + 1);
    const double current = current_score();
    if (current + remaining < reject_below * n) return 0;
    if (current + remaining * (1.0 - greediness) < reject_below * n) return 0;
  }
  const double raw = current_score() / n;
  return std::clamp(raw, 0.0, 1.0);
}

template <int kLanes>
void score_discrete_unit_group(const UnitGrad& g, const ShapeModel& model,
                               std::span<const DiscreteShapePoint> points,
                               std::size_t first_center_index, int live_mask, double greediness,
                               double reject_below, double* scores) {
  constexpr int kAllLanes = (1 << kLanes) - 1;
  live_mask &= kAllLanes;
  for (int lane = 0; lane < kLanes; ++lane)
    scores[lane] = 0;
  if (live_mask == 0 || points.empty()) return;
#if MVKIT_SHAPE_HAS_SSE2
  const float n = static_cast<float>(points.size());
  const bool ignore_local_polarity = model.metric() == ShapeMetric::IgnoreLocalPolarity;
  const bool ignore_global_polarity = model.metric() == ShapeMetric::IgnoreGlobalPolarity;
  const __m128 zero = _mm_setzero_ps();
  const __m128 sign = _mm_set1_ps(-0.0F);
  __m128 pos = zero;
  __m128 neg = zero;
  int rejected_mask = kAllLanes & ~live_mask;
  float done = 0;
  const float reject_total = static_cast<float>(reject_below) * n;
  const float greedy_remaining_factor = 1.0F - static_cast<float>(greediness);
  const auto base = static_cast<std::ptrdiff_t>(first_center_index);
  const auto accumulate = [&](const DiscreteShapePoint& point) {
    const auto index = static_cast<std::size_t>(base + point.image_offset);
    // 连续中心的梯度是 SoA 行内相邻元素，kLanes=4 时一次 loadu 填满 XMM。
    const float* __restrict nx_ptr = g.nx.data() + index;
    const float* __restrict ny_ptr = g.ny.data() + index;
    const __m128 nx = kLanes >= 4 ? _mm_loadu_ps(nx_ptr) : load2_unit_ps(nx_ptr);
    const __m128 ny = kLanes >= 4 ? _mm_loadu_ps(ny_ptr) : load2_unit_ps(ny_ptr);
    const __m128 dot = _mm_add_ps(_mm_mul_ps(ny, _mm_set1_ps(point.normal_row)),
                                  _mm_mul_ps(nx, _mm_set1_ps(point.normal_column)));
    if (ignore_local_polarity) {
      pos = _mm_add_ps(pos, _mm_andnot_ps(sign, dot));
    } else {
      pos = _mm_add_ps(pos, _mm_max_ps(zero, dot));
      if (ignore_global_polarity) neg = _mm_add_ps(neg, _mm_max_ps(zero, _mm_sub_ps(zero, dot)));
    }
  };
  const auto reject_ordinary = [&](float remaining) {
    const __m128 current = ignore_global_polarity ? _mm_max_ps(pos, neg) : pos;
    const __m128 reject_limit = _mm_set1_ps(reject_total);
    rejected_mask |=
        _mm_movemask_ps(_mm_cmplt_ps(_mm_add_ps(current, _mm_set1_ps(remaining)), reject_limit)) &
        kAllLanes;
  };
  const auto reject_greedy = [&](float remaining) {
    const __m128 current = ignore_global_polarity ? _mm_max_ps(pos, neg) : pos;
    const __m128 reject_limit = _mm_set1_ps(reject_total);
    rejected_mask |=
        _mm_movemask_ps(_mm_cmplt_ps(
            _mm_add_ps(current, _mm_set1_ps(remaining * greedy_remaining_factor)), reject_limit)) &
        kAllLanes;
  };
  const std::size_t greedy_index =
      greediness > 0 && reject_below > 0
          ? static_cast<std::size_t>(
                greedy_prefix(n, static_cast<float>(greediness), static_cast<float>(reject_below)))
          : points.size();
  const std::size_t prefix = std::min(greedy_index, points.size());
  std::size_t i = 0;
  for (; i < prefix; ++i) {
    accumulate(points[i]);
    done += 1.0F;
    if (reject_below > 0) {
      reject_ordinary(n - done);
      if ((rejected_mask & live_mask) == live_mask) return;
    }
  }
  for (; i < points.size(); ++i) {
    accumulate(points[i]);
    done += 1.0F;
    if (reject_below <= 0) continue;
    const float remaining = n - done;
    reject_ordinary(remaining);
    reject_greedy(remaining);
    if ((rejected_mask & live_mask) == live_mask) return;
  }
  alignas(16) float pos_values[4];
  alignas(16) float neg_values[4];
  _mm_store_ps(pos_values, pos);
  _mm_store_ps(neg_values, neg);
  for (int lane = 0; lane < kLanes; ++lane) {
    if ((live_mask & (1 << lane)) == 0) continue;
    if ((rejected_mask & (1 << lane)) != 0) continue;
    const double raw =
        (ignore_global_polarity ? std::max(pos_values[lane], neg_values[lane]) : pos_values[lane]) /
        n;
    scores[lane] = std::clamp(raw, 0.0, 1.0);
  }
#else
  for (int lane = 0; lane < kLanes; ++lane) {
    if ((live_mask & (1 << lane)) == 0) continue;
    scores[lane] = score_discrete_unit_points(g, model, points,
                                              first_center_index + static_cast<std::size_t>(lane),
                                              greediness, reject_below);
  }
#endif
}

#if MVKIT_SHAPE_HAS_SSE2
inline __m128i load_i8_as_i16x4(const std::int8_t* __restrict values, int lanes) noexcept {
  if (lanes >= 4) {
    int packed = 0;
    std::memcpy(&packed, values, 4);
    const __m128i bytes = _mm_cvtsi32_si128(packed);
    return _mm_srai_epi16(_mm_unpacklo_epi8(bytes, bytes), 8);
  }
  std::int16_t packed = 0;
  std::memcpy(&packed, values, 2);
  const __m128i bytes = _mm_cvtsi32_si128(static_cast<int>(packed) & 0xFFFF);
  return _mm_srai_epi16(_mm_unpacklo_epi8(bytes, bytes), 8);
}

inline __m128i abs_epi32_sse2(__m128i value) noexcept {
  const __m128i mask = _mm_srai_epi32(value, 31);
  return _mm_sub_epi32(_mm_xor_si128(value, mask), mask);
}
#endif

double score_discrete_i8_points(const std::int8_t* __restrict qnx,
                                const std::int8_t* __restrict qny, const ShapeModel& model,
                                std::span<const DiscreteShapePoint> points,
                                std::size_t center_index, double greediness, double reject_below) {
  const double n = static_cast<double>(points.size());
  if (n <= 0) return 0;
  int pos = 0;
  int neg = 0;
  const bool ignore_local_polarity = model.metric() == ShapeMetric::IgnoreLocalPolarity;
  const bool ignore_global_polarity = model.metric() == ShapeMetric::IgnoreGlobalPolarity;
  const auto base = static_cast<std::ptrdiff_t>(center_index);
  const int reject_total = reject_below > 0 ? static_cast<int>(reject_below * n * kUnitQuantSq) : 0;
  const auto accumulate = [&](const DiscreteShapePoint& point) {
    const auto index = static_cast<std::size_t>(base + point.image_offset);
    const int dot =
        static_cast<int>(qny[index]) * point.qn_row + static_cast<int>(qnx[index]) * point.qn_col;
    if (ignore_local_polarity) {
      pos += dot < 0 ? -dot : dot;
    } else {
      if (dot > 0) pos += dot;
      if (ignore_global_polarity && dot < 0) neg -= dot;
    }
  };
  const auto current_score = [&] {
    return ignore_global_polarity ? (pos > neg ? pos : neg) : pos;
  };
  const std::size_t greedy_begin =
      greediness > 0 && reject_below > 0
          ? static_cast<std::size_t>(greedy_prefix(n, greediness, reject_below))
          : points.size();
  const std::size_t prefix = std::min(greedy_begin, points.size());
  std::size_t done = 0;
  for (; done < prefix; ++done) {
    accumulate(points[done]);
    if (reject_below > 0 &&
        current_score() + static_cast<int>(n - static_cast<double>(done + 1)) * kUnitQuantSq <
            reject_total)
      return 0;
  }
  for (; done < points.size(); ++done) {
    accumulate(points[done]);
    if (reject_below <= 0) continue;
    const int remaining = static_cast<int>(n - static_cast<double>(done + 1)) * kUnitQuantSq;
    const int current = current_score();
    if (current + remaining < reject_total) return 0;
    if (current + static_cast<int>(static_cast<double>(remaining) * (1.0 - greediness)) <
        reject_total)
      return 0;
  }
  const double raw = static_cast<double>(current_score()) / (n * kUnitQuantSq);
  return std::clamp(raw, 0.0, 1.0);
}

template <int kLanes>
void score_discrete_i8_group(const std::int8_t* __restrict qnx, const std::int8_t* __restrict qny,
                             const ShapeModel& model, std::span<const DiscreteShapePoint> points,
                             std::size_t first_center_index, int live_mask, double greediness,
                             double reject_below, double* scores) {
  constexpr int kAllLanes = (1 << kLanes) - 1;
  live_mask &= kAllLanes;
  for (int lane = 0; lane < kLanes; ++lane)
    scores[lane] = 0;
  if (live_mask == 0 || points.empty()) return;
#if MVKIT_SHAPE_HAS_SSE2
  const float n = static_cast<float>(points.size());
  const bool ignore_local_polarity = model.metric() == ShapeMetric::IgnoreLocalPolarity;
  const bool ignore_global_polarity = model.metric() == ShapeMetric::IgnoreGlobalPolarity;
  const __m128i zero = _mm_setzero_si128();
  __m128i pos = zero;
  __m128i neg = zero;
  int rejected_mask = kAllLanes & ~live_mask;
  float done = 0;
  const int reject_total = static_cast<int>(static_cast<float>(reject_below) * n * kUnitQuantSq);
  const __m128i reject_i32 = _mm_set1_epi32(reject_total);
  const float greedy_remaining_factor = 1.0F - static_cast<float>(greediness);
  const auto base = static_cast<std::ptrdiff_t>(first_center_index);
  const auto accumulate = [&](const DiscreteShapePoint& point) {
    const auto index = static_cast<std::size_t>(base + point.image_offset);
    // 相邻中心的 int8 法向是连续字节；madd 成 4 路 i32 点积。
    const __m128i nx16 = load_i8_as_i16x4(qnx + index, kLanes);
    const __m128i ny16 = load_i8_as_i16x4(qny + index, kLanes);
    const __m128i pairs = _mm_unpacklo_epi16(ny16, nx16);
    const auto nr = static_cast<std::uint16_t>(point.qn_row);
    const auto nc = static_cast<std::uint16_t>(point.qn_col);
    const __m128i coef =
        _mm_set1_epi32((static_cast<unsigned>(nc) << 16) | static_cast<unsigned>(nr));
    __m128i dot = _mm_madd_epi16(pairs, coef);
    if (ignore_local_polarity) {
      pos = _mm_add_epi32(pos, abs_epi32_sse2(dot));
    } else {
      pos = _mm_add_epi32(pos, _mm_and_si128(dot, _mm_cmpgt_epi32(dot, zero)));
      if (ignore_global_polarity)
        neg =
            _mm_add_epi32(neg, _mm_and_si128(_mm_sub_epi32(zero, dot), _mm_cmplt_epi32(dot, zero)));
    }
  };
  const auto current_i32 = [&] {
    if (!ignore_global_polarity) return pos;
    const __m128i pos_ge = _mm_cmpgt_epi32(pos, neg);
    return _mm_or_si128(_mm_and_si128(pos_ge, pos), _mm_andnot_si128(pos_ge, neg));
  };
  const auto reject_limit = [&](int remaining_q) {
    rejected_mask |= _mm_movemask_ps(_mm_castsi128_ps(_mm_cmplt_epi32(
                         _mm_add_epi32(current_i32(), _mm_set1_epi32(remaining_q)), reject_i32))) &
                     kAllLanes;
  };
  const std::size_t greedy_index =
      greediness > 0 && reject_below > 0
          ? static_cast<std::size_t>(
                greedy_prefix(n, static_cast<float>(greediness), static_cast<float>(reject_below)))
          : points.size();
  const std::size_t prefix = std::min(greedy_index, points.size());
  std::size_t i = 0;
  for (; i < prefix; ++i) {
    accumulate(points[i]);
    done += 1.0F;
    if (reject_below > 0) {
      reject_limit(static_cast<int>((n - done) * kUnitQuantSq));
      if ((rejected_mask & live_mask) == live_mask) return;
    }
  }
  for (; i < points.size(); ++i) {
    accumulate(points[i]);
    done += 1.0F;
    if (reject_below <= 0) continue;
    const int remaining = static_cast<int>((n - done) * kUnitQuantSq);
    reject_limit(remaining);
    reject_limit(static_cast<int>(static_cast<float>(remaining) * greedy_remaining_factor));
    if ((rejected_mask & live_mask) == live_mask) return;
  }
  alignas(16) int pos_values[4];
  alignas(16) int neg_values[4];
  _mm_store_si128(reinterpret_cast<__m128i*>(pos_values), pos);
  _mm_store_si128(reinterpret_cast<__m128i*>(neg_values), neg);
  const double inv_n = 1.0 / (static_cast<double>(n) * kUnitQuantSq);
  for (int lane = 0; lane < kLanes; ++lane) {
    if ((live_mask & (1 << lane)) == 0) continue;
    if ((rejected_mask & (1 << lane)) != 0) continue;
    const int raw_i =
        ignore_global_polarity ? std::max(pos_values[lane], neg_values[lane]) : pos_values[lane];
    scores[lane] = std::clamp(static_cast<double>(raw_i) * inv_n, 0.0, 1.0);
  }
#else
  for (int lane = 0; lane < kLanes; ++lane) {
    if ((live_mask & (1 << lane)) == 0) continue;
    scores[lane] = score_discrete_i8_points(qnx, qny, model, points,
                                            first_center_index + static_cast<std::size_t>(lane),
                                            greediness, reject_below);
  }
#endif
}

void score_discrete_live_interiors(const std::int8_t* __restrict qnx,
                                   const std::int8_t* __restrict qny, const ShapeModel& model,
                                   std::span<const DiscreteShapePoint> points, std::size_t index0,
                                   int lanes, int evidence, double greediness, double reject_below,
                                   double* scores, const int* remaining_bounds = nullptr,
                                   const PackedI8ShapePoint* packed_points = nullptr) {
  for (int lane = 0; lane < lanes; ++lane)
    scores[lane] = 0;
  if (evidence == 0 || points.empty()) return;
  if (lanes == 1) {
    scores[0] = score_discrete_i8_points(qnx, qny, model, points, index0, greediness, reject_below);
    return;
  }
#if MVKIT_SHAPE_HAS_AVX2_KERNEL
  if (simd::cpu_has_avx2()) {
    // 粗方向平面有 16 项守卫，2/4 lane 尾部可安全读八字节；仅活跃 lane 贡献或返回。
    double packed_scores[8];
    simd::avx2_kernels().score_i8_group8(
        qnx, qny, points.data(), points.size(), index0, evidence & ((1 << lanes) - 1),
        model.metric() == ShapeMetric::IgnoreLocalPolarity,
        model.metric() == ShapeMetric::IgnoreGlobalPolarity, greediness, reject_below,
        packed_scores, remaining_bounds, packed_points);
    std::copy_n(packed_scores, lanes, scores);
    return;
  }
#endif
  if (lanes >= 8) {
    const int low = evidence & 15;
    const int high = (evidence >> 4) & 15;
    if (low != 0)
      score_discrete_i8_group<4>(qnx, qny, model, points, index0, low, greediness, reject_below,
                                 scores);
    if (high != 0)
      score_discrete_i8_group<4>(qnx, qny, model, points, index0 + 4, high, greediness,
                                 reject_below, scores + 4);
  } else if (lanes >= 4) {
    score_discrete_i8_group<4>(qnx, qny, model, points, index0, evidence, greediness, reject_below,
                               scores);
  } else {
    score_discrete_i8_group<2>(qnx, qny, model, points, index0, evidence, greediness, reject_below,
                               scores);
  }
}

template <class Points>
double score_rotated_points(const Grad& g, const ShapeModel& model, const Points& pts,
                            double point_radius, double pyramid_scale, double full_row,
                            double full_col, double ca, double sa, double scale, double greediness,
                            double reject_below, int max_deformation, bool bilinear = true) {
  const double row = full_row / pyramid_scale;
  const double col = full_col / pyramid_scale;
  const double min_mag = model.min_contrast() / std::max(1.0, pyramid_scale);
  const double min_mag_squared = min_mag * min_mag;
  const int deform = std::max(0, static_cast<int>(std::lround(static_cast<double>(max_deformation) /
                                                              std::max(1.0, pyramid_scale))));
  const double n = static_cast<double>(pts.size());
  if (n <= 0) return 0;
  double pos = 0;
  double neg = 0;
  double done = 0;
  const bool ignore_local_polarity = model.metric() == ShapeMetric::IgnoreLocalPolarity;
  const bool ignore_global_polarity = model.metric() == ShapeMetric::IgnoreGlobalPolarity;
  const bool allow_border = model.border_shape_models();
  const double interior_margin = std::abs(scale) * point_radius + static_cast<double>(deform) + 1.0;
  const bool interior = row >= interior_margin && col >= interior_margin &&
                        row + interior_margin < static_cast<double>(g.h) &&
                        col + interior_margin < static_cast<double>(g.w);
  for (const auto& p : pts) {
    const double rr0 = row + scale * (-sa * p.column + ca * p.row);
    const double cc0 = col + scale * (ca * p.column + sa * p.row);
    // 模型法向为单位长度，旋转保范数，不为每候选每点重复开方归一化。
    const double nr = -sa * p.normal_column + ca * p.normal_row;
    const double nc = ca * p.normal_column + sa * p.normal_row;
    double best_pos = 0;
    double best_neg = 0;
    if (deform == 0) {
      double gx, gy;
      const bool sampled = interior
                               ? (sample_components_interior(g, rr0, cc0, &gx, &gy, bilinear), true)
                               : sample_components(g, rr0, cc0, &gx, &gy, bilinear);
      if (!sampled) {
        if (!allow_border) return 0;
      } else {
        const double mag_squared = gx * gx + gy * gy;
        if (mag_squared >= min_mag_squared) {
          const double dot = (nr * gy + nc * gx) / std::max(1e-12, std::sqrt(mag_squared));
          if (ignore_local_polarity) {
            best_pos = std::abs(dot);
          } else {
            best_pos = std::max(0.0, dot);
            if (ignore_global_polarity) best_neg = std::max(0.0, -dot);
          }
        }
      }
    } else {
      bool any = false;
      for (int k = -deform; k <= deform; ++k) {
        const double rr = rr0 + static_cast<double>(k) * nr;
        const double cc = cc0 + static_cast<double>(k) * nc;
        double gx, gy;
        const bool sampled = interior
                                 ? (sample_components_interior(g, rr, cc, &gx, &gy, bilinear), true)
                                 : sample_components(g, rr, cc, &gx, &gy, bilinear);
        if (!sampled) {
          if (!allow_border) return 0;
          continue;
        }
        any = true;
        const double mag_squared = gx * gx + gy * gy;
        if (mag_squared < min_mag_squared) continue;
        const double dot = (nr * gy + nc * gx) / std::max(1e-12, std::sqrt(mag_squared));
        if (ignore_local_polarity) {
          best_pos = std::max(best_pos, std::abs(dot));
        } else {
          best_pos = std::max(best_pos, std::max(0.0, dot));
          if (ignore_global_polarity) best_neg = std::max(best_neg, std::max(0.0, -dot));
        }
      }
      if (!any && !allow_border) return 0;
    }
    pos += best_pos;
    if (ignore_global_polarity) neg += best_neg;
    done += 1.0;
    if (reject_below > 0) {
      const double current = ignore_global_polarity ? std::max(pos, neg) : pos;
      const double remaining = n - done;
      if (current + remaining < reject_below * n) return 0;
      // greedy 上界前保留初始证据窗；预生成旋转降低粗离散噪声，但仍须容忍稀疏早期轮廓支撑。
      if (greediness > 0 && done >= greedy_prefix(n, greediness, reject_below) &&
          current + remaining * (1.0 - greediness) < reject_below * n)
        return 0;
    }
  }
  const double raw = (ignore_global_polarity ? std::max(pos, neg) : pos) / n;
  return std::clamp(raw, 0.0, 1.0);
}

template <class Points>
double score_rotated_unit_points(const UnitGrad& g, const ShapeModel& model, const Points& pts,
                                 double point_radius, double pyramid_scale, double full_row,
                                 double full_col, double ca, double sa, double scale,
                                 double greediness, double reject_below, int max_deformation) {
  const float row = static_cast<float>(full_row / pyramid_scale);
  const float col = static_cast<float>(full_col / pyramid_scale);
  const int deform = std::max(0, static_cast<int>(std::lround(static_cast<double>(max_deformation) /
                                                              std::max(1.0, pyramid_scale))));
  const float n = static_cast<float>(pts.size());
  if (n <= 0) return 0;
  float pos = 0;
  float neg = 0;
  float done = 0;
  const bool ignore_local_polarity = model.metric() == ShapeMetric::IgnoreLocalPolarity;
  const bool ignore_global_polarity = model.metric() == ShapeMetric::IgnoreGlobalPolarity;
  const bool allow_border = model.border_shape_models();
  const float ca_f = static_cast<float>(ca);
  const float sa_f = static_cast<float>(sa);
  const float scale_f = static_cast<float>(scale);
  const float interior_margin =
      std::abs(scale_f) * static_cast<float>(point_radius) + static_cast<float>(deform) + 1.0F;
  const bool interior = row >= interior_margin && col >= interior_margin &&
                        row + interior_margin < static_cast<float>(g.h) &&
                        col + interior_margin < static_cast<float>(g.w);
  const float reject_total = static_cast<float>(reject_below) * n;
  const float greedy_begin =
      greedy_prefix(n, static_cast<float>(greediness), static_cast<float>(reject_below));
  const float greedy_remaining_factor = 1.0F - static_cast<float>(greediness);
  for (const auto& p : pts) {
    const float rr0 =
        row + scale_f * (-sa_f * static_cast<float>(p.column) + ca_f * static_cast<float>(p.row));
    const float cc0 =
        col + scale_f * (ca_f * static_cast<float>(p.column) + sa_f * static_cast<float>(p.row));
    const float nr =
        -sa_f * static_cast<float>(p.normal_column) + ca_f * static_cast<float>(p.normal_row);
    const float nc =
        ca_f * static_cast<float>(p.normal_column) + sa_f * static_cast<float>(p.normal_row);
    float best_pos = 0;
    float best_neg = 0;
    if (deform == 0) {
      float nx, ny;
      const bool sampled = interior ? (sample_unit_components_interior(g, rr0, cc0, &nx, &ny), true)
                                    : sample_unit_components(g, rr0, cc0, &nx, &ny);
      if (!sampled) {
        if (!allow_border) return 0;
      } else {
        const float dot = nr * ny + nc * nx;
        if (ignore_local_polarity) {
          best_pos = std::abs(dot);
        } else {
          best_pos = std::max(0.0F, dot);
          if (ignore_global_polarity) best_neg = std::max(0.0F, -dot);
        }
      }
    } else {
      bool any = false;
      for (int k = -deform; k <= deform; ++k) {
        const float rr = rr0 + static_cast<float>(k) * nr;
        const float cc = cc0 + static_cast<float>(k) * nc;
        float nx, ny;
        const bool sampled = interior ? (sample_unit_components_interior(g, rr, cc, &nx, &ny), true)
                                      : sample_unit_components(g, rr, cc, &nx, &ny);
        if (!sampled) {
          if (!allow_border) return 0;
          continue;
        }
        any = true;
        const float dot = nr * ny + nc * nx;
        if (ignore_local_polarity) {
          best_pos = std::max(best_pos, std::abs(dot));
        } else {
          best_pos = std::max(best_pos, std::max(0.0F, dot));
          if (ignore_global_polarity) best_neg = std::max(best_neg, std::max(0.0F, -dot));
        }
      }
      if (!any && !allow_border) return 0;
    }
    pos += best_pos;
    if (ignore_global_polarity) neg += best_neg;
    done += 1.0F;
    if (reject_below > 0) {
      const float current = ignore_global_polarity ? std::max(pos, neg) : pos;
      const float remaining = n - done;
      if (current + remaining < reject_total) return 0;
      if (greediness > 0 && done >= greedy_begin &&
          current + remaining * greedy_remaining_factor < reject_total)
        return 0;
    }
  }
  const float raw = (ignore_global_polarity ? std::max(pos, neg) : pos) / n;
  return std::clamp(static_cast<double>(raw), 0.0, 1.0);
}

}  // namespace

std::vector<double> samples(double start, double extent, double step) {
  if (extent <= 1e-12) return {start};
  constexpr std::size_t max_samples = 1000000;
  const double intervals = extent / step;
  if (!(step > 0) || !std::isfinite(intervals) || std::ceil(intervals) >= max_samples)
    throw Exception(Status::LimitExceeded, "find_shape_model", "pose axis exceeds sample budget");
  const auto n = static_cast<std::size_t>(std::floor(intervals)) + 1;
  std::vector<double> v;
  v.reserve(static_cast<std::size_t>(std::ceil(intervals)) + 1);
  for (std::size_t i = 0; i < n; ++i)
    v.push_back(start + static_cast<double>(i) * step);
  if (v.empty() || v.back() < start + extent - 1e-9) v.push_back(start + extent);
  return v;
}

double score_points(const Grad& g, const ShapeModel& model, std::span<const ShapeModelPoint> pts,
                    double point_radius, double pyramid_scale, double full_row, double full_col,
                    double angle, double scale, double greediness, double reject_below,
                    int max_deformation, bool bilinear) {
  return score_rotated_points(g, model, pts, point_radius, pyramid_scale, full_row, full_col,
                              std::cos(angle), std::sin(angle), scale, greediness, reject_below,
                              max_deformation, bilinear);
}

double score_unit_points(const UnitGrad& g, const ShapeModel& model,
                         std::span<const ShapeModelPoint> pts, double point_radius,
                         double pyramid_scale, double full_row, double full_col, double angle,
                         double scale, double greediness, double reject_below,
                         int max_deformation) {
  return score_rotated_unit_points(g, model, pts, point_radius, pyramid_scale, full_row, full_col,
                                   std::cos(angle), std::sin(angle), scale, greediness,
                                   reject_below, max_deformation);
}

double score_pose_level(const Grad& g, const ShapeModel& model, std::size_t level, double full_row,
                        double full_col, double angle, double scale, double greediness,
                        double reject_below, int max_deformation, bool bilinear) {
  const auto& ml = model.levels()[level];
  return score_points(g, model, ml.points, ml.radius, ml.pyramid_scale, full_row, full_col, angle,
                      scale, greediness, reject_below, max_deformation, bilinear);
}

std::vector<MatchCandidate> coarse_to_fine(
    const Image& image, GradientPyramid& pyramid, const ShapeModel& model, double astart,
    double aextent, double smin, double smax, double min_score, SearchLevels levels,
    double greediness, bool scaled, int max_deformation, std::size_t candidate_limit,
    const TimeoutWatch& timeout, ShapeSearchDiagnostics* diagnostics,
    std::pmr::memory_resource* memory, CoarseAnglePhase phase, bool local_maxima,
    unsigned radix_trial_sort) {
  auto& gp = pyramid.gradients;
  auto& unit_gp = pyramid.unit_gradients;
  const std::size_t top = levels.coarsest;
  const double div = model.levels()[top].pyramid_scale;
  double astep = model.angle_step() * std::max(1.0, div);
  if (model.is_xld_model() && aextent > 0) {
    // Bound the arc displacement of half an angular cell by one coarse pixel.
    // A large requested step otherwise loses partial CAD models before their
    // pose can reach the geometric refinement. Treat it as an upper bound.
    const double limit = 2.0 / std::max(1.0, model.levels()[top].radius * smax);
    if (astep > limit) astep = aextent / std::ceil(aextent / limit);
  }
  // Half a coarse scale cell must move the most distant model point by at
  // most one level pixel. A large user step otherwise shifts the best coarse
  // translation beyond the refinement neighborhood before the true scale is
  // ever tested. Subdivide the requested interval uniformly so its endpoints
  // and each successive half-cell share the same refinement lattice.
  const double scale_span = smax - smin;
  const double requested_sstep = std::min(model.scale_step() * std::max(1.0, div),
                                          2.0 / std::max(1.0, model.levels()[top].radius));
  const double sstep = scaled && scale_span > 0
                           ? scale_span / std::ceil(scale_span / std::max(requested_sstep, 1e-6))
                           : std::max(requested_sstep, 1e-6);
  auto angles = select_angle_phase(samples(astart, aextent, astep), phase);
  if (angles.empty()) return {};
  auto scales =
      scaled ? samples(smin, smax - smin, std::max(sstep, 1e-6)) : std::vector<double>{1.0};
  const auto& top_points = model.levels()[top].points;
  // 缩减域仅约束候选中心，不使金字塔网格变成小数；
  // 除非边界/形变确需连续点，否则保留离散 SIMD 计划。
  const bool needs_continuous_points = model.border_shape_models() || max_deformation != 0;
  constexpr std::size_t max_plan_bytes = 512u * 1024u * 1024u;
  auto bytes_per_point =
      sizeof(DiscreteShapePoint) + (needs_continuous_points ? sizeof(ShapeModelPoint) : 0u);
#if MVKIT_SHAPE_HAS_AVX2_KERNEL
  const bool pack_points = simd::cpu_has_avx2();
  if (pack_points) bytes_per_point += sizeof(PackedI8ShapePoint);
#endif
  if (top_points.size() > (max_plan_bytes - sizeof(PreparedShapePose)) / bytes_per_point)
    throw Exception(Status::LimitExceeded, "find_shape_model",
                    "model exceeds prepared pose budget");
  const auto bytes_per_pose = sizeof(PreparedShapePose) + top_points.size() * bytes_per_point;
  if (angles.size() > max_plan_bytes / bytes_per_pose / scales.size())
    throw Exception(Status::LimitExceeded, "find_shape_model",
                    "pose grid exceeds prepared search budget");
  constexpr double coarse_score_factor = 0.45;
  constexpr double refinement_score_factor = 0.40;
  auto build_plan = [&] {
    auto result = std::make_shared<std::vector<PreparedShapePose>>();
    result->reserve(angles.size() * scales.size());
    for (double angle : angles) {
      const double ca = std::cos(angle);
      const double sa = std::sin(angle);
      for (double pose_scale : scales) {
        timeout.poll();
        result->emplace_back();
        auto& prepared = result->back();
        prepared.angle = angle;
        prepared.scale = pose_scale;
        if (needs_continuous_points) prepared.points.reserve(top_points.size());
        prepared.discrete_points.reserve(top_points.size());
        for (const auto& point : top_points) {
          ShapeModelPoint rotated{-sa * point.column + ca * point.row,
                                  ca * point.column + sa * point.row,
                                  -sa * point.normal_column + ca * point.normal_row,
                                  ca * point.normal_column + sa * point.normal_row, point.response};
          if (needs_continuous_points) prepared.points.push_back(rotated);
          const double scaled_row = pose_scale * rotated.row;
          const double scaled_col = pose_scale * rotated.column;
          // 原点修改/读取模型可能超过创建范围，在浮点/整数转换及打包窄化前验证。
          if (!std::isfinite(scaled_row) || !std::isfinite(scaled_col) ||
              std::abs(scaled_row) > 32760 || std::abs(scaled_col) > 32760)
            throw Exception(Status::InvalidArgument, "find_shape_model",
                            "scaled model offsets exceed discrete plan bounds");
          const int row_offset = static_cast<int>(std::floor(scaled_row + 0.5));
          const int col_offset = static_cast<int>(std::floor(scaled_col + 0.5));
          prepared.min_row = std::min(prepared.min_row, scaled_row);
          prepared.max_row = std::max(prepared.max_row, scaled_row);
          prepared.min_col = std::min(prepared.min_col, scaled_col);
          prepared.max_col = std::max(prepared.max_col, scaled_col);
          const auto n_row = static_cast<float>(rotated.normal_row);
          const auto n_col = static_cast<float>(rotated.normal_column);
          prepared.discrete_points.push_back(
              {static_cast<std::ptrdiff_t>(row_offset) *
                       static_cast<std::ptrdiff_t>(unit_gp[top].w) +
                   col_offset,
               static_cast<std::int16_t>(row_offset), static_cast<std::int16_t>(col_offset), n_row,
               n_col, quantize_unit_normal(n_row), quantize_unit_normal(n_col)});
        }
#if MVKIT_SHAPE_HAS_AVX2_KERNEL
        if (pack_points) {
          prepared.packed_points.reserve(prepared.discrete_points.size());
          for (const auto& point : prepared.discrete_points)
            prepared.packed_points.push_back(pack_i8_shape_point(point));
        }
#endif
        // 空间稀疏化后的强点已在前，直接作为锚点，不加入最弱末点，以免纹理背景产生假证据。
        const std::size_t anchor_count = std::min<std::size_t>(4, prepared.discrete_points.size());
        prepared.anchor_count = anchor_count;
        for (std::size_t anchor = 0; anchor < anchor_count; ++anchor)
          prepared.anchor_points[anchor] = prepared.discrete_points[anchor];
      }
    }
    return result;
  };
  std::shared_ptr<const std::vector<PreparedShapePose>> prepared_poses;
  if (model.model_cache_enabled() && model.search_cache()) {
    const ShapeSearchPlanKey key{top,    unit_gp[top].w,          astart, aextent, smin, smax,
                                 scaled, needs_continuous_points, phase};
    auto& cache = *model.search_cache();
    std::lock_guard lock(cache.mutex);
    auto& entry = cache.entries[phase == CoarseAnglePhase::Complementary ? 1 : 0];
    if (!entry.valid || !(entry.key == key)) {
      auto next = build_plan();
      auto& other = cache.entries[phase == CoarseAnglePhase::Complementary ? 0 : 1];
      auto paired_key = key;
      paired_key.phase = other.key.phase;
      if (phase == CoarseAnglePhase::Full || !(paired_key == other.key)) other = {};
      entry.key = key;
      entry.plan = std::move(next);
      entry.valid = true;
    }
    prepared_poses = entry.plan;
  } else {
    prepared_poses = build_plan();
  }
  std::vector<MatchCandidate> cand;
  const auto domain = image.domain();
  const auto domain_bounds = domain.bounding_box();
  const bool rectangular_domain =
      domain_bounds && domain_bounds->row_min >= 0 && domain_bounds->col_min >= 0 &&
      domain_bounds->row_max < static_cast<std::int64_t>(image.height()) &&
      domain_bounds->col_max < static_cast<std::int64_t>(image.width()) &&
      domain.area() ==
          static_cast<std::uint64_t>(domain_bounds->row_max - domain_bounds->row_min + 1) *
              static_cast<std::uint64_t>(domain_bounds->col_max - domain_bounds->col_min + 1);
  const std::int64_t stride = static_cast<std::int64_t>(std::max(1.0, div));
  const bool allow_border = model.border_shape_models();
  const auto coarse_begin =
      diagnostics ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
  const auto runs = domain.runs();
  const auto& unit_top = unit_gp[top];
  const std::size_t coarse_n = unit_top.w * unit_top.h;
  auto& coarse_qnx = pyramid.coarse_qnx;
  auto& coarse_qny = pyramid.coarse_qny;
  if (coarse_qnx.size() != coarse_n + 16u) {
    coarse_qnx.resize(coarse_n + 16u);
    coarse_qny.resize(coarse_n + 16u);
    quantize_unit_maps(unit_top.nx.data(), unit_top.ny.data(), coarse_qnx.data(), coarse_qny.data(),
                       coarse_n);
  }
  const std::int8_t* qnx = coarse_qnx.data();
  const std::int8_t* qny = coarse_qny.data();
  const bool use_polarity = model.metric() == ShapeMetric::UsePolarity;

#if MVKIT_SHAPE_HAS_AVX2_KERNEL
  const bool have_avx2 = simd::cpu_has_avx2();
#else
  const bool have_avx2 = false;
#endif
  std::pmr::vector<int> coarse_remaining_bounds(memory);
#if MVKIT_SHAPE_HAS_AVX2_KERNEL
  simd::I8ScoreSetup coarse_score_setup{};
  if (have_avx2 && !prepared_poses->empty()) {
    coarse_remaining_bounds.resize(prepared_poses->front().discrete_points.size());
    simd::prepare_i8_remaining_bounds(coarse_remaining_bounds.data(),
                                      coarse_remaining_bounds.size(), greediness,
                                      min_score * coarse_score_factor);
    coarse_score_setup = simd::prepare_i8_score_setup(coarse_remaining_bounds.size(), greediness,
                                                      min_score * coarse_score_factor);
  }
#endif
  const bool legacy_scan = mv::runtime::getenv_or_null("MVKIT_SHAPE_LEGACY_SCAN") != nullptr;
  std::span<const std::int8_t> coarse_query_pairs;
  if (have_avx2 && !legacy_scan && max_deformation == 0 && !allow_border &&
      static_cast<double>(domain.area()) / (div * div) >= 128) {
    // 每查询交错配对一次，避免每候选每模板点反复读两平面再 unpack；
    // 七对补零使掩码 AVX2 尾部即使末模型点到最终像素，也可读八中心。
    if (pyramid.coarse_query_pairs.empty()) {
      pyramid.coarse_query_pairs.resize(2 * (coarse_n + 7));
      for (std::size_t i = 0; i < coarse_n; ++i) {
        pyramid.coarse_query_pairs[2 * i] = qny[i];
        pyramid.coarse_query_pairs[2 * i + 1] = qnx[i];
      }
    }
    coarse_query_pairs = pyramid.coarse_query_pairs;
  }
  // 足够内部工作量可摊销时才建立查询索引；几何控制分派，不按图像名称或预期结果选择。
  const char* direction_policy = mv::runtime::getenv_or_null("MVKIT_SHAPE_DIRECTION_INDEX");
  // 增量 Map 在较小搜索量即可摊销，优于旧逐法向独立位图写入。
  constexpr double direction_index_min_work = 300000.0;
  const auto possible_work = static_cast<double>(coarse_n) * prepared_poses->size();
  const bool consider_direction_index =
      !coarse_query_pairs.empty() && (direction_policy ? std::string_view(direction_policy) == "1"
                                                       : possible_work >= direction_index_min_work);
  double interior_work = 0;
  std::size_t domain_centers = 0;
  bool compatible_anchors = true;
  if (consider_direction_index) {
    for (const auto& run : runs) {
      if (run.row < 0 || static_cast<std::size_t>(run.row) >= image.height() || run.row % stride)
        continue;
      const auto first = (std::int64_t(run.col_begin) + stride - 1) / stride;
      const auto last = std::int64_t(run.col_end) / stride;
      if (last >= first) domain_centers += static_cast<std::size_t>(last - first + 1);
    }
    for (const auto& pose : *prepared_poses) {
      compatible_anchors &= pose.anchor_count == 4 && pose.packed_points.size() >= 4;
      interior_work +=
          std::max(0.0, static_cast<double>(unit_top.w) - (pose.max_col - pose.min_col)) *
          std::max(0.0, static_cast<double>(unit_top.h) - (pose.max_row - pose.min_row));
    }
  }
  const auto estimated_work =
      std::min(interior_work, static_cast<double>(domain_centers) * prepared_poses->size());
  bool use_direction_index = consider_direction_index && compatible_anchors &&
                             (direction_policy ? std::string_view(direction_policy) == "1"
                                               : estimated_work >= direction_index_min_work &&
                                                     interior_work >= 0.5 * possible_work);
  const bool verify_direction_index =
      mv::runtime::getenv_or_null("MVKIT_SHAPE_VERIFY_DIRECTION_INDEX") != nullptr;
  DirectionEvidence direction_index(memory);
  std::pmr::vector<std::array<std::size_t, 4>> direction_ids(memory);
  std::pmr::vector<std::array<std::size_t, 2>> direction_batches(memory);
  if (use_direction_index) {
    const auto index_begin = std::chrono::steady_clock::now();
    std::pmr::vector<std::uint32_t> normals(memory);
    direction_ids.resize(prepared_poses->size());
    if (diagnostics) direction_batches.resize(prepared_poses->size());
    for (std::size_t p = 0; p < prepared_poses->size(); ++p) {
      const auto& pose = (*prepared_poses)[p];
      for (std::size_t a = 0; a < pose.anchor_count; ++a) {
        const auto normal = pose.packed_points[a].normal_pair;
        const auto found = std::find(normals.begin(), normals.end(), normal);
        const auto id = static_cast<std::size_t>(found - normals.begin());
        if (found == normals.end()) normals.push_back(normal);
        direction_ids[p][a] = id;
      }
    }
    const auto words = (coarse_n + 63) / 64 + 1;
    DirectionEvidence::BuildMaps build_maps = nullptr;
#if MVKIT_SHAPE_HAS_AVX2_KERNEL
    if (have_avx2) build_maps = simd::build_direction_maps_avx2;
#endif
    // 每查询严格 Map 预算，强制诊断策略也受限制。
    if (normals.size() > (32u * 1024u * 1024u / sizeof(std::uint64_t)) / words)
      use_direction_index = false;
    else
      direction_index.build(
          coarse_qnx, coarse_qny, normals, kEvidenceDotThr, use_polarity, build_maps,
          [](const void* context) {
            static_cast<const TimeoutWatch*>(context)->poll();
          },
          &timeout);
    if (diagnostics)
      std::fprintf(
          stderr,
          "mvkit_direction_index build_us=%.3f normals=%zu anchors=%zu pixels=%zu bytes=%zu\n",
          elapsed_us(index_begin, std::chrono::steady_clock::now()), normals.size(),
          prepared_poses->size() * 4, coarse_n, normals.size() * ((coarse_n + 63) / 64 + 1) * 8);
  }

  // 查询相关位姿不变量不进入持久模型缓存。
  struct PoseScanSetup {
    std::int64_t minimum_column{}, maximum_column{};
    int min_anchor_hits{};
    std::ptrdiff_t anchor_offsets[4]{};
    std::int8_t anchor_qn_row[4]{}, anchor_qn_col[4]{};
  };

  auto process_run = [&](std::size_t run_index, std::vector<MatchCandidate>& output,
                         std::size_t& run_evaluated, std::size_t& run_accepted,
                         std::size_t& run_scored, std::size_t pose_begin, std::size_t pose_end,
                         const PoseScanSetup& setup) {
    const auto& run = runs[run_index];
    std::size_t run_polls = 0;
    // 只有 coarse_runs 已验证并对齐的行进入此 worker。
    const double coarse_row = static_cast<double>(run.row) / div;
    const auto& unit = unit_gp[top];
    for (std::size_t pose_index = pose_begin; pose_index < pose_end; ++pose_index) {
      const auto& prepared = (*prepared_poses)[pose_index];
      const bool row_inside = max_deformation == 0 && coarse_row + prepared.min_row >= 0.0 &&
                              coarse_row + prepared.max_row <= static_cast<double>(unit.h - 1);
      if (max_deformation == 0 && !allow_border && !row_inside) continue;
      const int min_anchor_hits = setup.min_anchor_hits;
      const auto anchors = std::span(prepared.anchor_points.data(), prepared.anchor_count);
      const auto* anchor_offsets = setup.anchor_offsets;
      const auto* anchor_qn_row = setup.anchor_qn_row;
      const auto* anchor_qn_col = setup.anchor_qn_col;
      auto has_anchor_evidence = [&](std::size_t candidate_center) {
        const auto base = static_cast<std::ptrdiff_t>(candidate_center);
        int hits = 0;
        for (std::size_t a = 0; a < prepared.anchor_count; ++a) {
          const auto& anchor = prepared.anchor_points[a];
          const auto index = static_cast<std::size_t>(base + anchor.image_offset);
          if (i8_dot(qny[index], qnx[index], anchor.qn_row, anchor.qn_col, use_polarity) >
              kEvidenceDotThr) {
            ++hits;
            if (hits >= min_anchor_hits) return true;
          }
        }
        return false;
      };
      const double reject_below = min_score * coarse_score_factor;
      auto emit_if_accepted = [&](std::int64_t full_column, double score) {
        if (score < reject_below) return;
        if (diagnostics) ++run_accepted;
        output.push_back({static_cast<double>(run.row), static_cast<double>(full_column),
                          prepared.angle, prepared.scale, score});
      };
      auto score_one = [&](std::int64_t full_column, std::size_t discrete_center, bool interior) {
        if (interior)
          return score_discrete_i8_points(qnx, qny, model, prepared.discrete_points,
                                          discrete_center, greediness, reject_below);
        return score_rotated_unit_points(unit, model, prepared.points, model.levels()[top].radius,
                                         div, static_cast<double>(run.row),
                                         static_cast<double>(full_column), 1.0, 0.0, prepared.scale,
                                         greediness, reject_below, max_deformation);
      };
      auto score_live_interiors = [&](std::size_t index0, int lanes, int evidence, double* scores) {
        score_discrete_live_interiors(
            qnx, qny, model, prepared.discrete_points, index0, lanes, evidence, greediness,
            reject_below, scores,
            coarse_remaining_bounds.size() == prepared.discrete_points.size()
                ? coarse_remaining_bounds.data()
                : nullptr,
            prepared.packed_points.empty() ? nullptr : prepared.packed_points.data());
      };
      std::int64_t column_begin = run.col_begin;
      std::int64_t column_end = run.col_end;
      const bool clipped_interior = max_deformation == 0 && !allow_border;
      if (clipped_interior) {
        column_begin = std::max(column_begin, setup.minimum_column);
        column_end = std::min(column_end, setup.maximum_column);
      }
      // 行已位于全局金字塔晶格，列也须同样对齐，否则缩减域游程所有中心都走标量连续坐标路径。
      const auto remainder = column_begin % stride;
      if (remainder != 0) column_begin += remainder > 0 ? stride - remainder : -remainder;
      if (column_begin > column_end) continue;
      constexpr bool integral_center = true;
      const auto center_row = run.row / stride;
      auto center_col = column_begin / stride;
      const double max_center_col = static_cast<double>(unit.w - 1);
      for (std::int64_t c = column_begin; c <= column_end;) {
#if MVKIT_SHAPE_HAS_AVX2_KERNEL
        if (!legacy_scan && have_avx2 && clipped_interior && prepared.anchor_count == 4 &&
            prepared.packed_points.size() >= 4 &&
            coarse_remaining_bounds.size() == prepared.packed_points.size()) {
          const auto available = static_cast<std::size_t>((column_end - c) / stride + 1);
          // 保留最终标量 lane 的 Double 阈值/归一化，仅原 2/4 lane SIMD 尾部并入 AVX2 游程。
          const auto centers = std::min<std::size_t>(64, available) & ~std::size_t{1};
          if (centers != 0) {
            timeout.poll();
            std::uint64_t evidence_bits = 0;
            if (use_direction_index) {
              const auto base = static_cast<std::ptrdiff_t>(center_row * unit.w + center_col);
              std::array<std::uint64_t, 4> bits;
              for (std::size_t a = 0; a < 4; ++a)
                bits[a] = direction_index.window(
                    direction_ids[pose_index][a],
                    static_cast<std::size_t>(base + prepared.packed_points[a].image_offset));
              evidence_bits = DirectionEvidence::combine(bits, min_anchor_hits);
              if (centers < 64) evidence_bits &= (std::uint64_t{1} << centers) - 1;
              if (verify_direction_index) {
                for (std::size_t lane = 0; lane < centers; ++lane)
                  if (has_anchor_evidence(static_cast<std::size_t>(base) + lane) !=
                      ((evidence_bits >> lane) & 1))
                    throw std::logic_error("Direction evidence differs from anchor predicate");
              }
              if (diagnostics) {
                direction_batches[pose_index][0] += (centers + 7) / 8;
                for (auto remaining = evidence_bits; remaining;) {
                  const auto group = std::countr_zero(remaining) & ~7;
                  remaining &= ~(std::uint64_t{255} << group);
                  ++direction_batches[pose_index][1];
                }
              }
              if (!evidence_bits && reject_below > 0) {
                if (diagnostics) run_evaluated += centers;
                c += static_cast<std::int64_t>(centers) * stride;
                center_col += static_cast<std::int64_t>(centers);
                continue;
              }
            }
            double scores[64];
            std::uint64_t accepted_mask = 0;
            const auto scored = simd::scan_i8_run_avx2(
                qnx, qny, prepared.packed_points.data(), prepared.packed_points.size(),
                static_cast<std::size_t>(center_row) * unit.w +
                    static_cast<std::size_t>(center_col),
                centers, min_anchor_hits, kEvidenceDotThr, use_polarity,
                model.metric() == ShapeMetric::IgnoreLocalPolarity,
                model.metric() == ShapeMetric::IgnoreGlobalPolarity, greediness, reject_below,
                coarse_remaining_bounds.data(), scores, &accepted_mask,
                coarse_query_pairs.empty() ? nullptr : coarse_query_pairs.data(),
                use_direction_index ? &evidence_bits : nullptr, &coarse_score_setup);
            if (diagnostics) {
              run_evaluated += centers;
              run_scored += scored;
            }
            while (accepted_mask) {
              const auto lane = std::countr_zero(accepted_mask);
              emit_if_accepted(c + static_cast<std::int64_t>(lane) * stride, scores[lane]);
              accepted_mask &= accepted_mask - 1;
            }
            c += static_cast<std::int64_t>(centers) * stride;
            center_col += static_cast<std::int64_t>(centers);
            continue;
          }
        }
#endif
        const bool has_eighth = have_avx2 && integral_center && c + 7 * stride <= column_end;
        const bool has_fourth = integral_center && c + 3 * stride <= column_end;
        const bool has_second = c + stride <= column_end;
        const auto center_index = integral_center ? static_cast<std::size_t>(center_row) * unit.w +
                                                        static_cast<std::size_t>(center_col)
                                                  : 0u;
        auto center_inside = [&](double extra_col) {
          const double first_center_col = static_cast<double>(c) / div;
          return row_inside && first_center_col + extra_col + prepared.min_col >= 0.0 &&
                 first_center_col + extra_col + prepared.max_col <= max_center_col;
        };
#if MVKIT_SHAPE_HAS_AVX2_KERNEL
        const bool pack8 =
            has_eighth && (clipped_interior || (center_inside(0.0) && center_inside(7.0)));
        if (pack8) {
          run_polls += 8u;
          if ((run_polls & 63) == 0) timeout.poll();
          if (diagnostics) run_evaluated += 8u;
          const int evidence =
#if MVKIT_SHAPE_HAS_AVX2_KERNEL
              simd::avx2_kernels().i8_group_evidence_mask(
                  qnx, qny, anchor_offsets, anchor_qn_row, anchor_qn_col, prepared.anchor_count,
                  center_index, min_anchor_hits, kEvidenceDotThr, use_polarity, 8);
#else
              i8_group_evidence_mask_offsets(qnx, qny, anchor_offsets, anchor_qn_row, anchor_qn_col,
                                             prepared.anchor_count, center_index, 8,
                                             min_anchor_hits, kEvidenceDotThr, use_polarity);
#endif
          double pack_scores8[8] = {0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0};
          if (evidence != 0) {
            if (diagnostics) run_scored += static_cast<std::size_t>(live_lane_count(evidence, 8));
#if MVKIT_SHAPE_HAS_AVX2_KERNEL
            simd::avx2_zeroupper();
#endif
            score_live_interiors(center_index, 8, evidence, pack_scores8);
          }
          for (int lane = 0; lane < 8; ++lane)
            emit_if_accepted(c + lane * stride, pack_scores8[lane]);
          c += 8 * stride;
          center_col += 8;
          continue;
        }
#endif
        const bool pack4 =
            has_fourth && (clipped_interior || (center_inside(0.0) && center_inside(3.0)));
        if (pack4) {
#if MVKIT_SHAPE_HAS_AVX2_KERNEL
          // VZEROUPPER 本身要求 AVX；编译了 AVX2 翻译单元不代表宿主或所选策略可执行。
          if (have_avx2) simd::avx2_zeroupper();
#endif
          run_polls += 4u;
          if ((run_polls & 63) == 0) timeout.poll();
          if (diagnostics) run_evaluated += 4u;
          int evidence = i8_group_evidence_mask<4>(qnx, qny, anchors, center_index, min_anchor_hits,
                                                   kEvidenceDotThr, use_polarity);
          double pack_scores[4] = {0.0, 0.0, 0.0, 0.0};
          if (evidence != 0) {
            if (diagnostics) run_scored += static_cast<std::size_t>(live_lane_count(evidence, 4));
            score_live_interiors(center_index, 4, evidence, pack_scores);
          }
          for (int lane = 0; lane < 4; ++lane)
            emit_if_accepted(c + lane * stride, pack_scores[lane]);
          c += 4 * stride;
          center_col += 4;
          continue;
        }
        run_polls += has_second ? 2u : 1u;
        if ((run_polls & 63) == 0) timeout.poll();
        if (diagnostics) run_evaluated += has_second ? 2u : 1u;
        const bool first_inside = clipped_interior || center_inside(0.0);
        const bool second_inside = has_second && (clipped_interior || center_inside(1.0));
        const bool first_interior = integral_center && first_inside;
        const bool second_interior = has_second && integral_center && second_inside;
        const bool first_rejected = max_deformation == 0 && !allow_border && !first_inside;
        const bool second_rejected =
            has_second && max_deformation == 0 && !allow_border && !second_inside;
        double pair_scores[2] = {0.0, 0.0};
        const int pair_evidence = first_interior && second_interior ? [&] {
          return i8_group_evidence_mask<2>(qnx, qny, anchors, center_index, min_anchor_hits,
                                           kEvidenceDotThr, use_polarity);
        }()
                                                                    : 0;
        const bool first_has_evidence =
            !first_rejected &&
            (!first_interior ||
             (second_interior ? (pair_evidence & 1) != 0 : has_anchor_evidence(center_index)));
        const bool second_has_evidence =
            !second_rejected && (!second_interior || (pair_evidence & 2) != 0);
        if (first_has_evidence || second_has_evidence) {
          if (diagnostics) {
            if (first_has_evidence) ++run_scored;
            if (has_second && second_has_evidence) ++run_scored;
          }
          if (first_interior && second_interior) {
            const int evidence = (first_has_evidence ? 1 : 0) | (second_has_evidence ? 2 : 0);
            score_live_interiors(center_index, 2, evidence, pair_scores);
          } else {
            if (first_has_evidence) pair_scores[0] = score_one(c, center_index, first_interior);
            if (has_second && second_has_evidence)
              pair_scores[1] = score_one(c + stride, center_index + 1, second_interior);
          }
        }
        emit_if_accepted(c, pair_scores[0]);
        if (has_second) emit_if_accepted(c + stride, pair_scores[1]);
        c += has_second ? 2 * stride : stride;
        center_col += has_second ? 2 : 1;
      }
    }
  };
  // 两个执行器都按位姿分区，各位姿独占结果，合并序不受 worker 数影响；
  // 不能只为串行路径丢弃 2x2 块方向或收紧锚点要求。
  std::vector<std::size_t> coarse_runs;
  for (std::size_t i = 0; i < runs.size(); ++i) {
    if (runs[i].row >= 0 && static_cast<std::size_t>(runs[i].row) < image.height() &&
        runs[i].row % stride == 0)
      coarse_runs.push_back(i);
  }

  struct PoseResults {
    std::vector<MatchCandidate> candidates;
    std::size_t evaluated{}, accepted{}, scored{};
  };

  std::vector<PoseResults> results(prepared_poses->size());
  auto search_poses = [&](mv::runtime::IndexRange range) {
    for (std::size_t pose = range.begin; pose < range.end; ++pose) {
      auto& result = results[pose];
      const auto& prepared = (*prepared_poses)[pose];
      PoseScanSetup setup;
      setup.min_anchor_hits = min_anchor_hits_for_search(min_score, prepared.anchor_count,
                                                         prepared.discrete_points.size());
      if (max_deformation == 0 && !allow_border) {
        setup.minimum_column = static_cast<std::int64_t>(std::ceil(-prepared.min_col * div));
        setup.maximum_column = static_cast<std::int64_t>(
            std::floor((static_cast<double>(unit_top.w - 1) - prepared.max_col) * div));
      }
      for (std::size_t a = 0; a < prepared.anchor_count; ++a) {
        setup.anchor_offsets[a] = prepared.anchor_points[a].image_offset;
        setup.anchor_qn_row[a] = prepared.anchor_points[a].qn_row;
        setup.anchor_qn_col[a] = prepared.anchor_points[a].qn_col;
      }
      for (auto row : coarse_runs)
        process_run(row, result.candidates, result.evaluated, result.accepted, result.scored, pose,
                    pose + 1, setup);
    }
  };
  if (image.width() * image.height() >= mv::imageproc::ExecutionContext::kFilterParallelWork)
    mv::runtime::parallel_for(0, results.size(), 1, search_poses);
  else
    search_poses({0, results.size()});
  std::pmr::vector<double> peak_scores(memory);
  if (local_maxima) peak_scores.resize(coarse_n);
  for (auto& result : results) {
    if (local_maxima && !result.candidates.empty()) {
      std::fill(peak_scores.begin(), peak_scores.end(), -std::numeric_limits<double>::infinity());
      for (const auto& p : result.candidates)
        peak_scores[std::size_t(p.row / div) * unit_top.w + std::size_t(p.column / div)] = p.score;
      result.candidates.erase(
          std::remove_if(
              result.candidates.begin(), result.candidates.end(),
              [&](const auto& p) {
                const auto r = std::int64_t(p.row / div), c = std::int64_t(p.column / div);
                for (int dr = -1; dr <= 1; ++dr)
                  for (int dc = -1; dc <= 1; ++dc) {
                    if ((!dr && !dc) || r + dr < 0 || c + dc < 0 ||
                        r + dr >= std::int64_t(unit_top.h) || c + dc >= std::int64_t(unit_top.w))
                      continue;
                    const auto other =
                        peak_scores[std::size_t(r + dr) * unit_top.w + std::size_t(c + dc)];
                    if (other > p.score || (other == p.score && (dr < 0 || (!dr && dc < 0))))
                      return true;
                  }
                return false;
              }),
          result.candidates.end());
    }
    cand.insert(cand.end(), std::make_move_iterator(result.candidates.begin()),
                std::make_move_iterator(result.candidates.end()));
    if (diagnostics) {
      diagnostics->coarse_evaluated += result.evaluated;
      diagnostics->coarse_accepted += result.accepted;
      diagnostics->coarse_scored += result.scored;
    }
  }
  if (diagnostics && use_direction_index) {
    std::size_t total = 0, live = 0;
    for (const auto& batches : direction_batches) {
      total += batches[0];
      live += batches[1];
    }
    std::fprintf(stderr, "mvkit_direction_batches total=%zu live=%zu skipped=%zu\n", total, live,
                 total - live);
  }
  if (diagnostics)
    diagnostics->coarse_us += elapsed_us(coarse_begin, std::chrono::steady_clock::now());
  if (cand.size() > candidate_limit) {
    std::nth_element(cand.begin(), cand.begin() + static_cast<std::ptrdiff_t>(candidate_limit),
                     cand.end(), better_match);
    cand.resize(candidate_limit);
  }
  std::sort(cand.begin(), cand.end(), better_match);
  if (diagnostics)
    for (const auto& x :
         std::span<const MatchCandidate>{cand}.first(std::min<std::size_t>(cand.size(), 8)))
      std::fprintf(
          stderr,
          "mvkit_shape_parent level=%zu row=%.9g column=%.9g angle=%.9g scale=%.9g score=%.9g\n",
          top, x.row, x.column, x.angle, x.scale, x.score);
  const auto refine_begin =
      diagnostics ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
  for (std::size_t l = top; l > levels.finest; --l) {
    if (cand.empty()) break;
    timeout.poll();
    const auto prepare_begin =
        diagnostics ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const std::size_t finer = l - 1;
    if (finer == levels.finest)
      ensure_finest_u8_components(image, gp[finer], model, cand, max_deformation);
    else {
      const auto& ml = model.levels()[finer];
#if MVKIT_SHAPE_HAS_AVX2_KERNEL
      if (have_avx2 && max_deformation == 0 &&

          !model.border_shape_models()) {
        ensure_i16_from_gray(gp[finer], pyramid.gray_levels[finer], ml.pyramid_scale, ml.radius,
                             cand, max_deformation);
      }
#endif
      if (!gp[finer].has_integer_components()) {
        ensure_unit_for_candidates(unit_gp[finer], pyramid.gray_levels[finer],
                                   model.min_contrast() / std::max(1.0, ml.pyramid_scale),
                                   ml.pyramid_scale, ml.radius, cand, max_deformation);
      }
    }
    const auto generate_begin =
        diagnostics ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    if (diagnostics) diagnostics->refine_prepare_us += elapsed_us(prepare_begin, generate_begin);
    // A parent lattice cell is subdivided on the finer level. Reusing the
    // parent spacing skips the intermediate position/angle/scale phases;
    // e.g. .9 and 1.1 can never reach 1.0 with a .2 scale increment.
    const double step = model.levels()[finer].pyramid_scale;

    // 角度/尺度晶格键仍在生成集合中，有序 trial 缓冲仅需空间键。
    struct RefinementTrial {
      MatchCandidate candidate;
      std::int64_t row_key{};
      std::int64_t column_key{};
    };

    struct TrialKey {
      std::int64_t row;
      std::int64_t column;
      std::int64_t angle;
      std::int64_t scale;
    };

    const std::size_t trial_multiplier = scaled ? 81u : 27u;
    const std::size_t maximum_trials = cand.size() * trial_multiplier;
    std::vector<RefinementTrial> trials;
    trials.reserve(maximum_trials);
    // 相邻父项常产生重复晶格试探，生成时用紧凑开放寻址集合，
    // 不物化全部重复后排序完整 candidate_count*27/81 数组。
    std::size_t key_capacity = 1;
    while (key_capacity < std::max<std::size_t>(8, maximum_trials * 2u))
      key_capacity <<= 1;
    // 仅读取占用槽，不清零数 MiB 键数组，其生命周期复用查询 scratch。
    PmrBuffer<TrialKey> trial_keys(key_capacity, memory);
    std::pmr::vector<std::uint8_t> trial_key_used(key_capacity, 0u, memory);
    const auto mix_key = [](std::uint64_t value) noexcept {
      value ^= value >> 30;
      value *= UINT64_C(0xbf58476d1ce4e5b9);
      value ^= value >> 27;
      value *= UINT64_C(0x94d049bb133111eb);
      return value ^ (value >> 31);
    };
    const auto trial_slot = [&](const TrialKey& key) {
      std::uint64_t hash = mix_key(static_cast<std::uint64_t>(key.row));
      hash ^= mix_key(static_cast<std::uint64_t>(key.column) + UINT64_C(0x9e3779b97f4a7c15));
      hash ^= mix_key(static_cast<std::uint64_t>(key.angle) + UINT64_C(0x3c6ef372fe94f82a));
      hash ^= mix_key(static_cast<std::uint64_t>(key.scale) + UINT64_C(0xdaa66d2c7ddef743));
      std::size_t slot = static_cast<std::size_t>(hash) & (key_capacity - 1u);
      for (;;) {
        if (trial_key_used[slot] == 0u) {
          return slot;
        }
        const auto& existing = trial_keys[slot];
        if (existing.row == key.row && existing.column == key.column &&
            existing.angle == key.angle && existing.scale == key.scale)
          return slot;
        slot = (slot + 1u) & (key_capacity - 1u);
      }
    };
    const auto insert_trial_key = [&](const TrialKey& key) {
      const auto slot = trial_slot(key);
      if (trial_key_used[slot]) return false;
      trial_key_used[slot] = 1;
      trial_keys[slot] = key;
      return true;
    };
    const double angle_quantum = astep * step / div;
    const double scale_quantum = sstep * step / div;
    for (const auto& base : cand) {
      std::array<double, 3> rows, columns, angles, scales;
      std::array<std::int64_t, 3> row_keys, column_keys, angle_keys, scale_keys, pixel_rows,
          pixel_columns;
      std::array<bool, 3> angle_valid, scale_valid;
      // 归属与晶格舍入只依赖单轴，不依赖全部 27/81 组合；
      // 每父项各值只算一次，重放原试探序及精确键。
      for (int offset = -1; offset <= 1; ++offset) {
        const auto k = static_cast<std::size_t>(offset + 1);
        rows[k] = base.row + offset * step;
        columns[k] = base.column + offset * step;
        row_keys[k] = static_cast<std::int64_t>(std::llround(rows[k] / step));
        column_keys[k] = static_cast<std::int64_t>(std::llround(columns[k] / step));
        pixel_rows[k] = static_cast<std::int64_t>(std::llround(rows[k]));
        pixel_columns[k] = static_cast<std::int64_t>(std::llround(columns[k]));
        angles[k] = base.angle + offset * angle_quantum;
        scales[k] = base.scale + offset * scale_quantum;
        angle_valid[k] = angles[k] >= astart - 1e-9 && angles[k] <= astart + aextent + 1e-9;
        scale_valid[k] = scales[k] >= smin - 1e-9 && scales[k] <= smax + 1e-9;
        if (angle_valid[k])
          angle_keys[k] =
              static_cast<std::int64_t>(std::llround((angles[k] - astart) / angle_quantum));
        if (scaled && scale_valid[k])
          scale_keys[k] =
              static_cast<std::int64_t>(std::llround((scales[k] - smin) / scale_quantum));
      }
      for (int dr = -1; dr <= 1; ++dr)
        for (int dc = -1; dc <= 1; ++dc) {
          const auto r = static_cast<std::size_t>(dr + 1), c = static_cast<std::size_t>(dc + 1);
          const bool inside = rectangular_domain ? pixel_rows[r] >= domain_bounds->row_min &&
                                                       pixel_rows[r] <= domain_bounds->row_max &&
                                                       pixel_columns[c] >= domain_bounds->col_min &&
                                                       pixel_columns[c] <= domain_bounds->col_max
                                                 : domain.contains(pixel_rows[r], pixel_columns[c]);
          if (!inside) continue;
          for (int da = -1; da <= 1; ++da)
            for (int ds = scaled ? -1 : 0; ds <= (scaled ? 1 : 0); ++ds) {
              const auto a = static_cast<std::size_t>(da + 1), s = static_cast<std::size_t>(ds + 1);
              if (!angle_valid[a] || !scale_valid[s]) continue;
              MatchCandidate x = base;
              x.row = rows[r];
              x.column = columns[c];
              x.angle = angles[a];
              x.scale = scales[s];
              const TrialKey key{row_keys[r], column_keys[c], angle_keys[a],
                                 scaled ? scale_keys[s] : 0};
              if (insert_trial_key(key)) trials.push_back({x, key.row, key.column});
            }
        }
    }
    std::vector<MatchCandidate> next;
    next.reserve(trials.size());
    const auto& ml = model.levels()[finer];
    std::shared_ptr<const PreparedPointSoA> point_soa;
    std::span<const float> prow, pcol, pnr, pnc;
    const bool avx_score =
#if MVKIT_SHAPE_HAS_AVX2_KERNEL
        have_avx2 && max_deformation == 0 &&

        !model.border_shape_models();
#else
        false;
#endif
#if MVKIT_SHAPE_HAS_AVX2_KERNEL
    // 局部候选/基线评分不消费整图缓存，仅整数 AVX2 路径可用时准备。
    if (avx_score && gp[finer].has_integer_components())
      maybe_prepare_gradient_caches(gp[finer], trials.size() * ml.points.size());
#endif
    if (avx_score) {
      point_soa = prepared_point_soa(model, finer);
      prow = point_soa->row;
      pcol = point_soa->column;
      pnr = point_soa->nr;
      pnc = point_soa->nc;
      // 单刚性方向时全部 trial 已属一组，平移晶格排序无评分用途。
      if ((aextent != 0 || scaled) &&
          (!radix_trial_sort ||
           !detail::try_radix_sort_trials(trials, memory, radix_trial_sort == 2)))
        std::sort(trials.begin(), trials.end(),
                  [](const RefinementTrial& a, const RefinementTrial& b) {
                    if (a.candidate.angle != b.candidate.angle)
                      return a.candidate.angle < b.candidate.angle;
                    if (a.candidate.scale != b.candidate.scale)
                      return a.candidate.scale < b.candidate.scale;
                    if (a.row_key != b.row_key) return a.row_key < b.row_key;
                    return a.column_key < b.column_key;
                  });
    }
    const auto score_begin =
        diagnostics ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    if (diagnostics) diagnostics->refine_generate_us += elapsed_us(generate_begin, score_begin);
    const double reject_refine = min_score * refinement_score_factor;
    const bool finest_level = finer == levels.finest;
    const bool i16_score = gp[finer].has_integer_components();
    const double min_mag = model.min_contrast() / std::max(1.0, ml.pyramid_scale);
    const float min_mag_sq = static_cast<float>(min_mag * min_mag);
    auto score_trial = [&](RefinementTrial& trial, bool use_pre_rotated, const float* pre_off_r,
                           const float* pre_off_c, const float* pre_rot_nr, const float* pre_rot_nc,
                           float pose_cosine, float pose_sine) {
      auto& x = trial.candidate;
      bool scored = false;
#if MVKIT_SHAPE_HAS_AVX2_KERNEL
      if (avx_score) {
        const double level_row = x.row / ml.pyramid_scale;
        const double level_col = x.column / ml.pyramid_scale;
        const double margin = std::abs(x.scale) * ml.radius + 1.0;
        const double level_h = static_cast<double>(i16_score ? gp[finer].h : unit_gp[finer].h);
        const double level_w = static_cast<double>(i16_score ? gp[finer].w : unit_gp[finer].w);
        const bool interior = level_row >= margin && level_col >= margin &&
                              level_row + margin < level_h && level_col + margin < level_w;
        if (interior) {
          if (use_pre_rotated) {
            if (i16_score) {
              x.score = score_i16_pre_rotated_components(
                  gp[finer], min_mag_sq, pre_off_r, pre_off_c, pre_rot_nr, pre_rot_nc, prow.size(),
                  static_cast<float>(level_row), static_cast<float>(level_col),
                  static_cast<float>(greediness), static_cast<float>(reject_refine),
                  static_cast<int>(model.metric()));
              scored = true;
            } else if (!finest_level) {
              x.score = simd::avx2_kernels().score_unit_pre_rotated_use_polarity(
                  unit_gp[finer].nx.data(), unit_gp[finer].ny.data(), unit_gp[finer].w, pre_off_r,
                  pre_off_c, pre_rot_nr, pre_rot_nc, prow.size(), static_cast<float>(level_row),
                  static_cast<float>(level_col), static_cast<float>(greediness),
                  static_cast<float>(reject_refine), static_cast<int>(model.metric()));
              scored = true;
            }
          } else {
            const auto ca = pose_cosine;
            const auto sa = pose_sine;
            if (i16_score) {
              x.score = score_i16_nearest_components(
                  gp[finer], min_mag_sq, prow.data(), pcol.data(), pnr.data(), pnc.data(),
                  prow.size(), static_cast<float>(level_row), static_cast<float>(level_col), ca, sa,
                  static_cast<float>(x.scale), static_cast<float>(greediness),
                  static_cast<float>(reject_refine), static_cast<int>(model.metric()));
              scored = true;
            } else if (!finest_level) {
              x.score = simd::avx2_kernels().score_unit_use_polarity(
                  unit_gp[finer].nx.data(), unit_gp[finer].ny.data(), unit_gp[finer].w, prow.data(),
                  pcol.data(), pnr.data(), pnc.data(), prow.size(), static_cast<float>(level_row),
                  static_cast<float>(level_col), ca, sa, static_cast<float>(x.scale),
                  static_cast<float>(greediness), static_cast<float>(reject_refine),
                  static_cast<int>(model.metric()));
              scored = true;
            }
          }
        }
      }
#endif
      if (!scored) {
        if (finest_level || i16_score) {
          x.score = score_pose_level(gp[finer], model, finer, x.row, x.column, x.angle, x.scale,
                                     greediness, reject_refine, max_deformation, false);
        } else {
          x.score = score_unit_points(unit_gp[finer], model, ml.points, ml.radius, ml.pyramid_scale,
                                      x.row, x.column, x.angle, x.scale, greediness, reject_refine,
                                      max_deformation);
        }
      }
      if (finest_level && model.is_xld_model() && x.score >= reject_refine) {
        if (avx_score && i16_score && x.row >= ml.radius * std::abs(x.scale) + 1 &&
            x.column >= ml.radius * std::abs(x.scale) + 1 &&
            x.row + ml.radius * std::abs(x.scale) + 1 < gp[finer].h &&
            x.column + ml.radius * std::abs(x.scale) + 1 < gp[finer].w && ml.pyramid_scale == 1) {
#if MVKIT_SHAPE_HAS_AVX2_KERNEL
          x.score = score_i16_bilinear_components(
              gp[finer], min_mag_sq, prow.data(), pcol.data(), pnr.data(), pnc.data(), prow.size(),
              static_cast<float>(x.row), static_cast<float>(x.column), pose_cosine, pose_sine,
              static_cast<float>(x.scale), 0.0F, static_cast<float>(min_score),
              static_cast<int>(model.metric()));
#endif
        } else {
          x.score = score_pose_level(gp[finer], model, finer, x.row, x.column, x.angle, x.scale, 0,
                                     min_score, max_deformation, true);
        }
        return x.score >= min_score;
      }
      return x.score >= reject_refine;
    };
    struct RefinementGroup {
      std::size_t begin{};
      std::size_t end{};
      bool pre_rotate{};
      float cosine{}, sine{};
      std::vector<MatchCandidate> accepted;
    };

    std::vector<RefinementGroup> groups;
    if (avx_score) {
      for (std::size_t begin = 0; begin < trials.size();) {
        std::size_t end = begin + 1;
        while (end < trials.size() &&
               trials[end].candidate.angle == trials[begin].candidate.angle &&
               trials[end].candidate.scale == trials[begin].candidate.scale)
          ++end;
        groups.push_back({begin,
                          end,
                          end - begin >= 2,
                          static_cast<float>(std::cos(trials[begin].candidate.angle)),
                          static_cast<float>(std::sin(trials[begin].candidate.angle)),
                          {}});
        begin = end;
      }
    } else {
      constexpr std::size_t trials_per_group = 64;
      for (std::size_t begin = 0; begin < trials.size(); begin += trials_per_group)
        groups.push_back(
            {begin, std::min(trials.size(), begin + trials_per_group), false, 0, 0, {}});
    }
    auto score_groups = [&](mv::runtime::IndexRange range) {
      std::vector<float> off_r;
      std::vector<float> off_c;
      std::vector<float> rot_nr;
      std::vector<float> rot_nc;
      std::array<float, 64> stack_r, stack_c, stack_nr, stack_nc;
      if (avx_score && prow.size() > 64) {
        off_r.resize(prow.size());
        off_c.resize(prow.size());
        rot_nr.resize(prow.size());
        rot_nc.resize(prow.size());
      }
      auto* r = prow.size() <= 64 ? stack_r.data() : off_r.data();
      auto* c = prow.size() <= 64 ? stack_c.data() : off_c.data();
      auto* nr = prow.size() <= 64 ? stack_nr.data() : rot_nr.data();
      auto* nc = prow.size() <= 64 ? stack_nc.data() : rot_nc.data();
      for (std::size_t group_index = range.begin; group_index < range.end; ++group_index) {
        auto& group = groups[group_index];
        group.accepted.reserve(group.end - group.begin);
#if MVKIT_SHAPE_HAS_AVX2_KERNEL
        if (group.pre_rotate) {
          const auto& x0 = trials[group.begin].candidate;
          simd::avx2_kernels().rotate_model_points(prow.data(), pcol.data(), pnr.data(), pnc.data(),
                                                   prow.size(), group.cosine, group.sine,
                                                   static_cast<float>(x0.scale), r, c, nr, nc);
        }
#endif
        for (std::size_t k = group.begin; k < group.end; ++k) {
          if (score_trial(trials[k], group.pre_rotate, r, c, nr, nc, group.cosine, group.sine))
            group.accepted.push_back(trials[k].candidate);
        }
      }
    };
    const std::size_t refinement_work = trials.size() * ml.points.size();
    // 候选逐项评分比图像滤波昂贵，采用较低工作量门限，让中等候选束受益而不调度微小细化集。
    constexpr std::size_t refinement_parallel_work = 128u * 1024u;
    if (groups.size() > 1 && refinement_work >= refinement_parallel_work)
      mv::runtime::parallel_for(0, groups.size(), 1, score_groups);
    else
      score_groups({0, groups.size()});
    for (auto& group : groups) {
      if (diagnostics) {
        diagnostics->refine_evaluated += group.end - group.begin;
        diagnostics->refine_accepted += group.accepted.size();
      }
      next.insert(next.end(), std::make_move_iterator(group.accepted.begin()),
                  std::make_move_iterator(group.accepted.end()));
    }
    if (local_maxima && finer > levels.finest) {
      PmrBuffer<double> lattice_scores(key_capacity, memory);
      for (std::size_t i = 0; i < key_capacity; ++i)
        if (trial_key_used[i]) lattice_scores[i] = -1;
      const auto key_of = [&](const MatchCandidate& x) {
        return TrialKey{std::llround(x.row / step), std::llround(x.column / step),
                        std::llround((x.angle - astart) / angle_quantum),
                        scaled ? std::llround((x.scale - smin) / scale_quantum) : 0};
      };
      for (const auto& x : next)
        lattice_scores[trial_slot(key_of(x))] = x.score;
      next.erase(std::remove_if(next.begin(), next.end(),
                                [&](const auto& x) {
                                  const auto key = key_of(x);
                                  for (int dr = -1; dr <= 1; ++dr)
                                    for (int dc = -1; dc <= 1; ++dc) {
                                      if (!dr && !dc) continue;
                                      const auto slot = trial_slot(TrialKey{
                                          key.row + dr, key.column + dc, key.angle, key.scale});
                                      if (!trial_key_used[slot]) continue;
                                      const auto other = lattice_scores[slot];
                                      if (other > x.score ||
                                          (other == x.score && (dr < 0 || (!dr && dc < 0))))
                                        return true;
                                    }
                                  return false;
                                }),
                 next.end());
    }
    const auto dedup_begin =
        diagnostics ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    if (diagnostics) diagnostics->refine_score_us += elapsed_us(score_begin, dedup_begin);
    std::sort(next.begin(), next.end(), [](const auto& a, const auto& b) {
      return a.score > b.score;
    });
    std::vector<MatchCandidate> dedup;
    for (auto x : next) {
      bool close = false;
      for (const auto& k : dedup) {
        if (std::abs(k.row - x.row) < 0.5 * step && std::abs(k.column - x.column) < 0.5 * step &&
            std::abs(k.angle - x.angle) < 0.5 * model.angle_step() * step &&
            std::abs(k.scale - x.scale) < 0.5 * model.scale_step() * step) {
          close = true;
          break;
        }
      }
      if (!close) dedup.push_back(x);
      if (dedup.size() >= candidate_limit) break;
    }
    cand = std::move(dedup);
    if (diagnostics)
      diagnostics->refine_dedup_us += elapsed_us(dedup_begin, std::chrono::steady_clock::now());
  }
  if (diagnostics)
    diagnostics->refine_us += elapsed_us(refine_begin, std::chrono::steady_clock::now());
  const auto final_begin =
      diagnostics ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
  if (diagnostics) diagnostics->final_candidates = cand.size();
  // XLD 最细 trial 在去重前已通过同一双线性评分，保留该精确值，不重复 gather。
  if (!(model.is_xld_model() && top > levels.finest)) {
#if MVKIT_SHAPE_HAS_AVX2_KERNEL
    {
      const auto& fine_ml = model.levels()[levels.finest];
      const auto& fine_g = gp[levels.finest];
      const bool avx_final = have_avx2 && max_deformation == 0 &&

                             !model.border_shape_models() && fine_g.has_integer_components() &&
                             !cand.empty() && !fine_ml.points.empty();
      if (avx_final) {
        const auto n = fine_ml.points.size();
        const auto fine_soa = prepared_point_soa(model, levels.finest);
        const auto& frow = fine_soa->row;
        const auto& fcol = fine_soa->column;
        const auto& fnr = fine_soa->nr;
        const auto& fnc = fine_soa->nc;
        const double min_mag = model.min_contrast() / std::max(1.0, fine_ml.pyramid_scale);
        const float min_mag_sq = static_cast<float>(min_mag * min_mag);
        for (auto& x : cand) {
          const double level_row = x.row / fine_ml.pyramid_scale;
          const double level_col = x.column / fine_ml.pyramid_scale;
          const double margin = std::abs(x.scale) * fine_ml.radius + 1.0;
          if (level_row >= margin && level_col >= margin &&
              level_row + margin < static_cast<double>(fine_g.h) &&
              level_col + margin < static_cast<double>(fine_g.w)) {
            x.score = score_i16_bilinear_components(
                fine_g, min_mag_sq, frow.data(), fcol.data(), fnr.data(), fnc.data(), n,
                static_cast<float>(level_row), static_cast<float>(level_col),
                static_cast<float>(std::cos(x.angle)), static_cast<float>(std::sin(x.angle)),
                static_cast<float>(x.scale), static_cast<float>(greediness), 0.0F,
                static_cast<int>(model.metric()));
          } else {
            x.score = score_pose_level(fine_g, model, levels.finest, x.row, x.column, x.angle,
                                       x.scale, greediness, 0.0, max_deformation);
          }
        }
      } else {
        for (auto& x : cand) {
          x.score = score_pose_level(gp[levels.finest], model, levels.finest, x.row, x.column,
                                     x.angle, x.scale, greediness, 0.0, max_deformation);
        }
      }
    }
#else
    for (auto& x : cand) {
      x.score = score_pose_level(gp[levels.finest], model, levels.finest, x.row, x.column, x.angle,
                                 x.scale, greediness, 0.0, max_deformation);
    }
#endif
  }
  if (diagnostics)
    diagnostics->final_score_us += elapsed_us(final_begin, std::chrono::steady_clock::now());
  cand.erase(std::remove_if(cand.begin(), cand.end(),
                            [&](const auto& x) {
                              return x.score < min_score;
                            }),
             cand.end());
  std::sort(cand.begin(), cand.end(), better_match);
  return cand;
}

}  // namespace mv::shape_matching::matcher_detail
