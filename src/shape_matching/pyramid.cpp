#include "pyramid.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string_view>
#include <utility>

#include <imageproc/execution_context.hpp>
#include <imageproc/gray_pyramid.hpp>
#include <imageproc/image_view.hpp>
#include <imageproc/pixel_dispatch.hpp>
#include <runtime/env.hpp>

namespace mv::shape_matching {

std::shared_ptr<ShapeModelSearchCache> make_shape_model_search_cache() {
  return std::make_shared<ShapeModelSearchCache>();
}

namespace matcher_detail {

using mv::core::Image;

std::shared_ptr<const PreparedPointSoA> prepared_point_soa(const ShapeModel& model,
                                                           std::size_t level, bool refinement) {
  const bool use_refinement = refinement && level == 0 && !model.refinement_points().empty();
  auto build = [&] {
    auto out = std::make_shared<PreparedPointSoA>();
    const std::span<const ShapeModelPoint> points =
        use_refinement ? std::span<const ShapeModelPoint>{model.refinement_points()}
                       : std::span<const ShapeModelPoint>{model.levels()[level].points};
    const auto n = points.size();
    out->row.resize(n);
    out->column.resize(n);
    out->nr.resize(n);
    out->nc.resize(n);
    for (std::size_t i = 0; i < n; ++i) {
      out->row[i] = static_cast<float>(points[i].row);
      out->column[i] = static_cast<float>(points[i].column);
      out->nr[i] = static_cast<float>(points[i].normal_row);
      out->nc[i] = static_cast<float>(points[i].normal_column);
    }
    return out;
  };
  if (!model.model_cache_enabled() || !model.search_cache()) return build();
  auto& cache = *model.search_cache();
  std::lock_guard lock(cache.mutex);
  if (cache.point_levels.empty()) cache.point_levels.resize(model.levels().size());
  auto& out = use_refinement ? cache.refinement_points : cache.point_levels[level];
  if (!out) out = build();
  return out;
}

bool clip_sobel_to_gray(const GrayLevel& src, std::size_t& r0, std::size_t& r1, std::size_t& c0,
                        std::size_t& c1) {
  if (src.limited) {
    const auto& v = src.valid;
    if (v.r0 >= v.r1 || v.c0 >= v.c1) return false;
    r0 = std::max(r0, v.r0 + (v.r0 != 0));
    r1 = std::min(r1, v.r1 - (v.r1 != src.h));
    c0 = std::max(c0, v.c0 + (v.c0 != 0));
    c1 = std::min(c1, v.c1 - (v.c1 != src.w));
    // 保留完整行 SIMD 晶格及标量尾部，ROI 变化不能让像素切换浮点路径。
    if (c0 != 0) c0 = 1 + ((c0 - 1 + 7) / 8) * 8;
    if (c1 != src.w && c1 != 0) c1 = 1 + ((c1 - 1) / 8) * 8;
  }
  return r0 < r1 && c0 < c1;
}

#if MVKIT_SHAPE_HAS_AVX2_KERNEL
void maybe_prepare_gradient_caches(Grad& g, std::size_t point_work) {
  if (!g.complete_owner || !simd::cpu_has_avx2()) return;
  auto& complete = *g.complete_owner;
  // 整图准备比稀疏/小候选束更贵；此工作量门限不改变试探生成或评分拒绝。
  const auto pixels = complete.w * complete.h;
  if (point_work < (pixels + 1) / 2) return;
  const bool diagnostics = mv::runtime::getenv_or_null("MVKIT_SHAPE_DIAGNOSTICS") != nullptr;
  const auto* packed_policy = mv::runtime::getenv_or_null("MVKIT_SHAPE_CACHE_PACKED_GRADIENT");
  if (complete.packed_components.empty() &&
      !(packed_policy && std::string_view(packed_policy) == "0")) {
    const auto begin =
        diagnostics ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const auto n = complete.w * complete.h;
    complete.packed_components = PmrBuffer<std::uint32_t>(n, complete.memory);
    simd::avx2_kernels().prepare_i16_packed_components(
        complete.gx_i16.data(), complete.gy_i16.data(), n, complete.packed_components.data());
    if (diagnostics)
      std::fprintf(
          stderr,
          "mvkit_shape_packed_gradient prepare_us=%.3f pixels=%zu point_work=%zu bytes=%zu\n",
          std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - begin)
              .count(),
          n, point_work, n * sizeof(std::uint32_t));
  }
  if (point_work < 2 * pixels) return;
  if (!complete.inverse_magnitude.empty()) return;
  const auto* policy = mv::runtime::getenv_or_null("MVKIT_SHAPE_CACHE_NORMALIZATION");
  if (policy && std::string_view(policy) == "0") return;
  const auto begin =
      diagnostics ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
  complete.inverse_magnitude = PmrBuffer<float>(complete.w * complete.h, complete.memory);
  simd::avx2_kernels().prepare_i16_inverse_magnitude(
      complete.gx_i16.data(), complete.gy_i16.data(), static_cast<float>(complete.integer_scale),
      complete.w * complete.h, complete.inverse_magnitude.data());
  if (diagnostics)
    std::fprintf(
        stderr,
        "mvkit_shape_inverse_magnitude prepare_us=%.3f pixels=%zu point_work=%zu bytes=%zu\n",
        std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - begin).count(),
        complete.w * complete.h, point_work, complete.w * complete.h * sizeof(float));
}
#endif

GrayLevel to_gray(const Image& image, std::pmr::memory_resource* memory) {
  mv::imageproc::ImageView view{image};
  GrayLevel out{image.width(), image.height(), memory};
  out.pixels = mv::imageproc::dispatch_scalar(image.pixel_type(), [&](auto tag) {
    using T = typename decltype(tag)::type;
    PmrFloatBuffer values(image.width() * image.height(), memory);
    for (std::size_t r = 0; r < image.height(); ++r) {
      const auto* row = view.row_as<T>(r);
      for (std::size_t c = 0; c < image.width(); ++c)
        values[r * image.width() + c] = static_cast<float>(row[c]);
    }
    return values;
  });
  return out;
}

GrayLevel downsample(const GrayLevel& src, std::pmr::memory_resource* memory,
                     const PyramidRect* region = nullptr, const TimeoutWatch* timeout = nullptr) {
  GrayLevel dst{std::max<std::size_t>(1, src.w / 2), std::max<std::size_t>(1, src.h / 2), memory};
  dst.pixels = PmrFloatBuffer(dst.w * dst.h, dst.memory);
  const PyramidRect bounds = region ? *region : PyramidRect{0, dst.h, 0, dst.w};
  dst.limited = region != nullptr;
  dst.valid = bounds;
  auto process_rows = [&](mv::runtime::IndexRange rows) {
    for (std::size_t r = rows.begin; r < rows.end; ++r) {
      if (timeout && (r & 31) == 0) timeout->poll();
      const std::size_t r0 = std::min(src.h - 1, 2 * r);
      const std::size_t r1 = std::min(src.h - 1, r0 + 1);
      const float* __restrict row0 = src.pixels.data() + r0 * src.w;
      const float* __restrict row1 = src.pixels.data() + r1 * src.w;
      float* __restrict out = dst.pixels.data() + r * dst.w;
      std::size_t c = bounds.c0;
#if MVKIT_SHAPE_HAS_SSE2
      // 一次读入 8 个源像素，两两相加后再与下一行平均，写出 4 个 float。
      const __m128 quarter = _mm_set1_ps(0.25F);
      for (; c + 4 <= bounds.c1 && 2 * c + 7 < src.w; c += 4) {
        const std::size_t c0 = 2 * c;
        const __m128 a0 = _mm_loadu_ps(row0 + c0);
        const __m128 a1 = _mm_loadu_ps(row0 + c0 + 4);
        const __m128 b0 = _mm_loadu_ps(row1 + c0);
        const __m128 b1 = _mm_loadu_ps(row1 + c0 + 4);
        const __m128 even = _mm_shuffle_ps(a0, a1, 0x88);
        const __m128 odd = _mm_shuffle_ps(a0, a1, 0xDD);
        const __m128 even_b = _mm_shuffle_ps(b0, b1, 0x88);
        const __m128 odd_b = _mm_shuffle_ps(b0, b1, 0xDD);
        const __m128 sum = _mm_add_ps(_mm_add_ps(even, odd), _mm_add_ps(even_b, odd_b));
        _mm_storeu_ps(out + c, _mm_mul_ps(sum, quarter));
      }
#endif
      for (; c < bounds.c1; ++c) {
        out[c] = mv::imageproc::box2_gray(row0, row1, c, src.w);
      }
    }
  };
  if (region)
    process_rows({bounds.r0, bounds.r1});
  else
    mv::imageproc::ExecutionContext::for_each_partition(
        dst.h, src.w * src.h, 256u * 1024u, process_rows, uniform_row_partitions(src.w * src.h));
  return dst;
}

void fill_unit_sobel_rows(const GrayLevel& src, UnitGrad& unit, float min_squared,
                          std::size_t row_begin, std::size_t row_end, bool parallel,
                          std::size_t col_begin = 0,
                          std::size_t col_end = static_cast<std::size_t>(-1)) {
  if (!unit.has_unit() || src.pixels.empty() || src.w != unit.w || src.h != unit.h || unit.w == 0 ||
      unit.h == 0)
    return;
  if (row_end > unit.h) row_end = unit.h;
  if (row_begin >= row_end) return;
  if (col_end > unit.w) col_end = unit.w;
  if (col_begin >= col_end) return;
  if (!clip_sobel_to_gray(src, row_begin, row_end, col_begin, col_end)) return;
  const bool full_width = col_begin == 0 && col_end == unit.w;
  auto process_rows = [&](mv::runtime::IndexRange rows) {
    for (std::size_t r = rows.begin; r < rows.end; ++r) {
      const std::size_t previous_row = r == 0 ? 0 : r - 1;
      const std::size_t next_row = r + 1 < unit.h ? r + 1 : unit.h - 1;
      const float* top = src.pixels.data() + previous_row * unit.w;
      const float* middle = src.pixels.data() + r * unit.w;
      const float* bottom = src.pixels.data() + next_row * unit.w;
      float* __restrict nx_row = unit.nx.data() + r * unit.w;
      float* __restrict ny_row = unit.ny.data() + r * unit.w;
      auto write_unit = [&](std::size_t c) {
        const std::size_t left = c == 0 ? 0 : c - 1;
        const std::size_t right = c + 1 < unit.w ? c + 1 : unit.w - 1;
        const float sx = (top[right] + 2.0F * middle[right] + bottom[right]) -
                         (top[left] + 2.0F * middle[left] + bottom[left]);
        const float sy = (bottom[left] + 2.0F * bottom[c] + bottom[right]) -
                         (top[left] + 2.0F * top[c] + top[right]);
        const float gx = sx * 0.25F;
        const float gy = sy * 0.25F;
        const float squared = gx * gx + gy * gy;
        if (squared >= min_squared) {
          const float inverse = 1.0F / std::sqrt(squared);
          nx_row[c] = gx * inverse;
          ny_row[c] = gy * inverse;
        } else {
          nx_row[c] = 0.0F;
          ny_row[c] = 0.0F;
        }
      };
      if (unit.w == 1) {
        write_unit(0);
        continue;
      }
      std::size_t c = col_begin;
      if (c == 0) {
        write_unit(0);
        c = 1;
      }
#if MVKIT_SHAPE_HAS_AVX2_KERNEL
      if ((full_width || src.limited) && simd::cpu_has_avx2()) {
        const auto offset = c - 1;
        c = offset + simd::avx2_kernels().unit_sobel_f32_row(
                         top + offset, middle + offset, bottom + offset, nx_row + offset,
                         ny_row + offset, col_end - offset + (col_end != unit.w), min_squared);
      } else
#endif
#if MVKIT_SHAPE_HAS_SSE2
      {
        const __m128 quarter = _mm_set1_ps(0.25F);
        const __m128 one = _mm_set1_ps(1.0F);
        const __m128 threshold = _mm_set1_ps(min_squared);
        const std::size_t simd_end = col_end < unit.w ? col_end : unit.w - 1;
        for (; c + 3 < simd_end; c += 4) {
          const __m128 top_left = _mm_loadu_ps(top + c - 1);
          const __m128 top_center = _mm_loadu_ps(top + c);
          const __m128 top_right = _mm_loadu_ps(top + c + 1);
          const __m128 middle_left = _mm_loadu_ps(middle + c - 1);
          const __m128 middle_right = _mm_loadu_ps(middle + c + 1);
          const __m128 bottom_left = _mm_loadu_ps(bottom + c - 1);
          const __m128 bottom_center = _mm_loadu_ps(bottom + c);
          const __m128 bottom_right = _mm_loadu_ps(bottom + c + 1);
          const __m128 sx = _mm_sub_ps(
              _mm_add_ps(_mm_add_ps(top_right, bottom_right),
                         _mm_add_ps(middle_right, middle_right)),
              _mm_add_ps(_mm_add_ps(top_left, bottom_left), _mm_add_ps(middle_left, middle_left)));
          const __m128 sy = _mm_sub_ps(
              _mm_add_ps(_mm_add_ps(bottom_left, bottom_right),
                         _mm_add_ps(bottom_center, bottom_center)),
              _mm_add_ps(_mm_add_ps(top_left, top_right), _mm_add_ps(top_center, top_center)));
          const __m128 gx = _mm_mul_ps(sx, quarter);
          const __m128 gy = _mm_mul_ps(sy, quarter);
          const __m128 squared = _mm_add_ps(_mm_mul_ps(gx, gx), _mm_mul_ps(gy, gy));
          const __m128 live = _mm_cmpge_ps(squared, threshold);
          const __m128 inverse = _mm_div_ps(one, _mm_sqrt_ps(squared));
          _mm_storeu_ps(nx_row + c, _mm_and_ps(live, _mm_mul_ps(gx, inverse)));
          _mm_storeu_ps(ny_row + c, _mm_and_ps(live, _mm_mul_ps(gy, inverse)));
        }
      }
#endif
      const std::size_t last = col_end;
      for (; c + 1 < last && c + 1 < unit.w; ++c)
        write_unit(c);
      if (last == unit.w)
        write_unit(unit.w - 1);
      else if (c < last)
        write_unit(c);
    }
  };
  if (parallel && full_width && row_begin == 0 && row_end == unit.h) {
    mv::imageproc::ExecutionContext::for_each_partition(unit.h, unit.w * unit.h, 256u * 1024u,
                                                        process_rows,
                                                        uniform_row_partitions(unit.w * unit.h));
  } else {
    process_rows({row_begin, row_end});
  }
}

void ensure_unit_for_candidates(UnitGrad& unit, const GrayLevel& gray, double min_magnitude,
                                double pyramid_scale, double radius,
                                const std::vector<MatchCandidate>& cand, int max_deformation) {
  if (unit.has_unit() || gray.pixels.empty() || cand.empty()) return;
  unit.ensure_storage();
  double row0 = static_cast<double>(unit.h);
  double row1 = 0.0;
  double col0 = static_cast<double>(unit.w);
  double col1 = 0.0;
  const double inv_scale = 1.0 / std::max(1.0, pyramid_scale);
  for (const auto& x : cand) {
    const double pad =
        std::abs(x.scale) * radius + static_cast<double>(max_deformation) * inv_scale + 8.0;
    const double level_row = x.row * inv_scale;
    const double level_col = x.column * inv_scale;
    row0 = std::min(row0, level_row - pad);
    row1 = std::max(row1, level_row + pad);
    col0 = std::min(col0, level_col - pad);
    col1 = std::max(col1, level_col + pad);
  }
  auto r_begin = static_cast<std::size_t>(std::max(0.0, std::floor(row0)));
  auto r_end =
      static_cast<std::size_t>(std::min(static_cast<double>(unit.h), std::ceil(row1) + 1.0));
  auto c_begin = static_cast<std::size_t>(std::max(0.0, std::floor(col0)));
  auto c_end =
      static_cast<std::size_t>(std::min(static_cast<double>(unit.w), std::ceil(col1) + 1.0));
  const bool large = r_end > r_begin && c_end > c_begin &&
                     (r_end - r_begin) * (c_end - c_begin) * 2 > unit.w * unit.h;
  if (large) {
    r_begin = 0;
    r_end = unit.h;
    c_begin = 0;
    c_end = unit.w;
  } else {
    if (r_begin > 0) --r_begin;
    if (r_end < unit.h) ++r_end;
    if (c_begin > 0) --c_begin;
    if (c_end < unit.w) ++c_end;
  }
  fill_unit_sobel_rows(gray, unit, static_cast<float>(min_magnitude * min_magnitude), r_begin,
                       r_end, r_end - r_begin == unit.h && c_end - c_begin == unit.w, c_begin,
                       c_end);
}

void fill_float_gray_i16_rows(const GrayLevel& src, Grad& g, std::size_t row_begin,
                              std::size_t row_end, std::size_t col_begin, std::size_t col_end) {
  if (!g.has_integer_components() || src.pixels.empty() || src.w != g.w || src.h != g.h ||
      g.w == 0 || g.h == 0)
    return;
  if (row_end > g.h) row_end = g.h;
  if (row_begin >= row_end) return;
  if (col_end > g.w) col_end = g.w;
  if (col_begin >= col_end) return;
  if (!clip_sobel_to_gray(src, row_begin, row_end, col_begin, col_end)) return;
  auto write_pixel = [&](std::size_t r, std::size_t c, std::size_t left, std::size_t right) {
    const std::size_t previous_row = r == 0 ? 0 : r - 1;
    const std::size_t next_row = r + 1 < g.h ? r + 1 : g.h - 1;
    const float* top = src.pixels.data() + previous_row * g.w;
    const float* middle = src.pixels.data() + r * g.w;
    const float* bottom = src.pixels.data() + next_row * g.w;
    const float sx = (top[right] + 2.0F * middle[right] + bottom[right]) -
                     (top[left] + 2.0F * middle[left] + bottom[left]);
    const float sy = (bottom[left] + 2.0F * bottom[c] + bottom[right]) -
                     (top[left] + 2.0F * top[c] + top[right]);
    const auto index = r * g.w + c;
    g.gx_i16[index] = static_cast<std::int16_t>(std::lround(sx));
    g.gy_i16[index] = static_cast<std::int16_t>(std::lround(sy));
  };
  for (std::size_t r = row_begin; r < row_end; ++r) {
    const std::size_t previous_row = r == 0 ? 0 : r - 1;
    const std::size_t next_row = r + 1 < g.h ? r + 1 : g.h - 1;
    const float* top = src.pixels.data() + previous_row * g.w;
    const float* middle = src.pixels.data() + r * g.w;
    const float* bottom = src.pixels.data() + next_row * g.w;
    std::size_t c = col_begin;
    if (c == 0) {
      write_pixel(r, 0, 0, g.w > 1 ? 1 : 0);
      c = 1;
    }
    const std::size_t last = col_end;
#if MVKIT_SHAPE_HAS_AVX2_KERNEL
    if (simd::cpu_has_avx2() && last > c + 8) {
      c = simd::avx2_kernels().sobel_f32_i16_row(top, middle, bottom, g.gx_i16.data() + r * g.w,
                                                 g.gy_i16.data() + r * g.w, g.w, c, last);
    }
#endif
    for (; c + 1 < last && c + 1 < g.w; ++c)
      write_pixel(r, c, c - 1, c + 1);
    if (last == g.w)
      write_pixel(r, g.w - 1, g.w > 1 ? g.w - 2 : 0, g.w - 1);
    else if (c < last)
      write_pixel(r, c, c == 0 ? 0 : c - 1, std::min(c + 1, g.w - 1));
  }
}

void ensure_i16_from_gray(Grad& g, const GrayLevel& gray, double pyramid_scale, double radius,
                          const std::vector<MatchCandidate>& cand, int max_deformation) {
  if (g.has_integer_components() || gray.pixels.empty() || cand.empty()) return;
  if (g.w != gray.w || g.h != gray.h || g.memory == nullptr) return;
  double row0 = static_cast<double>(g.h);
  double row1 = 0.0;
  double col0 = static_cast<double>(g.w);
  double col1 = 0.0;
  const double inv_scale = 1.0 / std::max(1.0, pyramid_scale);
  for (const auto& x : cand) {
    const double pad =
        std::abs(x.scale) * radius + static_cast<double>(max_deformation) * inv_scale + 8.0;
    const double level_row = x.row * inv_scale;
    const double level_col = x.column * inv_scale;
    row0 = std::min(row0, level_row - pad);
    row1 = std::max(row1, level_row + pad);
    col0 = std::min(col0, level_col - pad);
    col1 = std::max(col1, level_col + pad);
  }
  auto r_begin = static_cast<std::size_t>(std::max(0.0, std::floor(row0)));
  auto r_end = static_cast<std::size_t>(std::min(static_cast<double>(g.h), std::ceil(row1) + 1.0));
  auto c_begin = static_cast<std::size_t>(std::max(0.0, std::floor(col0)));
  auto c_end = static_cast<std::size_t>(std::min(static_cast<double>(g.w), std::ceil(col1) + 1.0));
  const bool large =
      r_end > r_begin && c_end > c_begin && (r_end - r_begin) * (c_end - c_begin) * 2 > g.w * g.h;
  if (large) {
    r_begin = 0;
    r_end = g.h;
    c_begin = 0;
    c_end = g.w;
  } else {
    if (r_begin > 0) --r_begin;
    if (r_end < g.h) ++r_end;
    if (c_begin > 0) --c_begin;
    if (c_end < g.w) ++c_end;
  }
  g.gx_i16 = PmrBuffer<std::int16_t>(g.w * g.h, g.memory);
  g.gy_i16 = PmrBuffer<std::int16_t>(g.w * g.h, g.memory);
  g.integer_scale = 0.25;
  fill_float_gray_i16_rows(gray, g, r_begin, r_end, c_begin, c_end);
}

std::pair<Grad, UnitGrad> gradient(const GrayLevel& src, double min_magnitude, bool keep_components,
                                   bool keep_unit, std::pmr::memory_resource* memory) {
  Grad g{src.w, src.h, memory};
  UnitGrad unit{src.w, src.h, memory, keep_unit};
  if (keep_components) {
    g.gx.assign(g.w * g.h, 0.0F);
    g.gy.assign(g.w * g.h, 0.0F);
  }
  const float min_squared = static_cast<float>(min_magnitude * min_magnitude);
  if (!keep_components && keep_unit) {
    if (src.limited) {
      std::fill_n(unit.nx.data(), unit.w * unit.h, 0.0F);
      std::fill_n(unit.ny.data(), unit.w * unit.h, 0.0F);
    }
    fill_unit_sobel_rows(src, unit, min_squared, 0, src.h, true);
    return {std::move(g), std::move(unit)};
  }
  auto process_rows = [&](mv::runtime::IndexRange rows) {
    for (std::size_t r = rows.begin; r < rows.end; ++r) {
      const std::size_t previous_row = r == 0 ? 0 : r - 1;
      const std::size_t next_row = r + 1 < g.h ? r + 1 : g.h - 1;
      const float* top = src.pixels.data() + previous_row * g.w;
      const float* middle = src.pixels.data() + r * g.w;
      const float* bottom = src.pixels.data() + next_row * g.w;
      auto write_gradient = [&](std::size_t c) {
        const std::size_t left = c == 0 ? 0 : c - 1;
        const std::size_t right = c + 1 < g.w ? c + 1 : g.w - 1;
        const float sx = (top[right] + 2.0F * middle[right] + bottom[right]) -
                         (top[left] + 2.0F * middle[left] + bottom[left]);
        const float sy = (bottom[left] + 2.0F * bottom[c] + bottom[right]) -
                         (top[left] + 2.0F * top[c] + top[right]);
        const auto index = r * g.w + c;
        const float gx = sx * 0.25F;
        const float gy = sy * 0.25F;
        if (keep_components) {
          g.gx[index] = gx;
          g.gy[index] = gy;
        }
        if (keep_unit) {
          const float squared = gx * gx + gy * gy;
          if (squared >= min_squared) {
            const float inverse = 1.0F / std::sqrt(squared);
            unit.nx[index] = gx * inverse;
            unit.ny[index] = gy * inverse;
          } else {
            unit.nx[index] = 0.0;
            unit.ny[index] = 0.0;
          }
        }
      };
      if (g.w == 1) {
        write_gradient(0);
        continue;
      }
      write_gradient(0);
      std::size_t c = 1;
#if MVKIT_SHAPE_HAS_AVX2_KERNEL
      if (!keep_components && keep_unit && simd::cpu_has_avx2()) {
        c = simd::avx2_kernels().unit_sobel_f32_row(top, middle, bottom, unit.nx.data() + r * g.w,
                                                    unit.ny.data() + r * g.w, g.w, min_squared);
      } else
#endif
#if MVKIT_SHAPE_HAS_SSE2
          if (!keep_components && keep_unit) {
        const __m128 quarter = _mm_set1_ps(0.25F);
        const __m128 one = _mm_set1_ps(1.0F);
        const __m128 threshold = _mm_set1_ps(min_squared);
        for (; c + 3 < g.w - 1; c += 4) {
          const __m128 top_left = _mm_loadu_ps(top + c - 1);
          const __m128 top_center = _mm_loadu_ps(top + c);
          const __m128 top_right = _mm_loadu_ps(top + c + 1);
          const __m128 middle_left = _mm_loadu_ps(middle + c - 1);
          const __m128 middle_right = _mm_loadu_ps(middle + c + 1);
          const __m128 bottom_left = _mm_loadu_ps(bottom + c - 1);
          const __m128 bottom_center = _mm_loadu_ps(bottom + c);
          const __m128 bottom_right = _mm_loadu_ps(bottom + c + 1);
          const __m128 sx = _mm_sub_ps(
              _mm_add_ps(_mm_add_ps(top_right, bottom_right),
                         _mm_add_ps(middle_right, middle_right)),
              _mm_add_ps(_mm_add_ps(top_left, bottom_left), _mm_add_ps(middle_left, middle_left)));
          const __m128 sy = _mm_sub_ps(
              _mm_add_ps(_mm_add_ps(bottom_left, bottom_right),
                         _mm_add_ps(bottom_center, bottom_center)),
              _mm_add_ps(_mm_add_ps(top_left, top_right), _mm_add_ps(top_center, top_center)));
          const __m128 gx = _mm_mul_ps(sx, quarter);
          const __m128 gy = _mm_mul_ps(sy, quarter);
          const __m128 squared = _mm_add_ps(_mm_mul_ps(gx, gx), _mm_mul_ps(gy, gy));
          const __m128 live = _mm_cmpge_ps(squared, threshold);
          const __m128 inverse = _mm_div_ps(one, _mm_sqrt_ps(squared));
          _mm_storeu_ps(unit.nx.data() + r * g.w + c, _mm_and_ps(live, _mm_mul_ps(gx, inverse)));
          _mm_storeu_ps(unit.ny.data() + r * g.w + c, _mm_and_ps(live, _mm_mul_ps(gy, inverse)));
        }
      }
#endif
      for (; c + 1 < g.w; ++c)
        write_gradient(c);
      write_gradient(g.w - 1);
    }
  };
  mv::imageproc::ExecutionContext::for_each_partition(g.h, g.w * g.h, 256u * 1024u, process_rows,
                                                      uniform_row_partitions(g.w * g.h));
  return {std::move(g), std::move(unit)};
}

std::pair<Grad, UnitGrad> gradient_u8(const Image& image, double min_magnitude,
                                      bool keep_components, bool keep_unit,
                                      std::pmr::memory_resource* memory) {
  mv::imageproc::ImageView view{image};
  Grad g{image.width(), image.height(), memory};
  UnitGrad unit{image.width(), image.height(), memory, keep_unit};
  if (keep_components) {
    g.gx_i16 = PmrBuffer<std::int16_t>(g.w * g.h, memory);
    g.gy_i16 = PmrBuffer<std::int16_t>(g.w * g.h, memory);
    g.integer_scale = 0.25;
  }
  // UInt8 Sobel 响应在共同 1/4 缩放前为整数；内循环留在此域，避免逐像素重复缩放浮点乘积。
  const double min_raw_squared = 16.0 * min_magnitude * min_magnitude;
  auto process_rows = [&](mv::runtime::IndexRange rows) {
    for (std::size_t r = rows.begin; r < rows.end; ++r) {
      const std::size_t previous_row = r == 0 ? 0 : r - 1;
      const std::size_t next_row = r + 1 < g.h ? r + 1 : g.h - 1;
      const auto* top = view.row_as<std::uint8_t>(previous_row);
      const auto* middle = view.row_as<std::uint8_t>(r);
      const auto* bottom = view.row_as<std::uint8_t>(next_row);
      auto write_gradient = [&](std::size_t c, std::size_t left, std::size_t right) {
        const int sx = (top[right] + 2 * middle[right] + bottom[right]) -
                       (top[left] + 2 * middle[left] + bottom[left]);
        const int sy =
            (bottom[left] + 2 * bottom[c] + bottom[right]) - (top[left] + 2 * top[c] + top[right]);
        const auto index = r * g.w + c;
        if (keep_components) {
          g.gx_i16[index] = static_cast<std::int16_t>(sx);
          g.gy_i16[index] = static_cast<std::int16_t>(sy);
        }
        if (keep_unit) {
          const int raw_squared = sx * sx + sy * sy;
          if (static_cast<double>(raw_squared) >= min_raw_squared) {
            const double inverse = 1.0 / std::sqrt(static_cast<double>(raw_squared));
            unit.nx[index] = static_cast<float>(static_cast<double>(sx) * inverse);
            unit.ny[index] = static_cast<float>(static_cast<double>(sy) * inverse);
          } else {
            unit.nx[index] = 0.0;
            unit.ny[index] = 0.0;
          }
        }
      };
      if (g.w == 1) {
        write_gradient(0, 0, 0);
        continue;
      }
      write_gradient(0, 0, 1);
      std::size_t c = 1;
#if MVKIT_SHAPE_HAS_AVX2_KERNEL
      if (keep_components && !keep_unit && simd::cpu_has_avx2()) {
        c = simd::avx2_kernels().sobel_u8_i16_row(top, middle, bottom, g.gx_i16.data() + r * g.w,
                                                  g.gy_i16.data() + r * g.w, g.w);
      } else
#endif
#if MVKIT_SHAPE_HAS_SSE2
        // 最细 UInt8 层只需带符号 Sobel 分量，用 x64 SSE2 处理八相邻像素；
        // 归一化留给确实使用单位梯度的粗层。
        if (keep_components && !keep_unit) {
          const __m128i zero = _mm_setzero_si128();
          auto load8_u16 = [&](const std::uint8_t* values) {
            return _mm_unpacklo_epi8(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(values)),
                                     zero);
          };
          for (; c + 7 < g.w - 1; c += 8) {
            const __m128i top_left = load8_u16(top + c - 1);
            const __m128i top_center = load8_u16(top + c);
            const __m128i top_right = load8_u16(top + c + 1);
            const __m128i middle_left = load8_u16(middle + c - 1);
            const __m128i middle_right = load8_u16(middle + c + 1);
            const __m128i bottom_left = load8_u16(bottom + c - 1);
            const __m128i bottom_center = load8_u16(bottom + c);
            const __m128i bottom_right = load8_u16(bottom + c + 1);
            const __m128i sx_right = _mm_add_epi16(_mm_add_epi16(top_right, bottom_right),
                                                   _mm_slli_epi16(middle_right, 1));
            const __m128i sx_left =
                _mm_add_epi16(_mm_add_epi16(top_left, bottom_left), _mm_slli_epi16(middle_left, 1));
            const __m128i sy_bottom = _mm_add_epi16(_mm_add_epi16(bottom_left, bottom_right),
                                                    _mm_slli_epi16(bottom_center, 1));
            const __m128i sy_top =
                _mm_add_epi16(_mm_add_epi16(top_left, top_right), _mm_slli_epi16(top_center, 1));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(g.gx_i16.data() + r * g.w + c),
                             _mm_sub_epi16(sx_right, sx_left));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(g.gy_i16.data() + r * g.w + c),
                             _mm_sub_epi16(sy_bottom, sy_top));
          }
        }
#endif
      for (; c + 1 < g.w; ++c)
        write_gradient(c, c - 1, c + 1);
      write_gradient(g.w - 1, g.w - 2, g.w - 1);
    }
  };
  mv::imageproc::ExecutionContext::for_each_partition(
      g.h, g.w * g.h, mv::imageproc::ExecutionContext::kFilterParallelWork, process_rows,
      uniform_row_partitions(g.w * g.h));
  return {std::move(g), std::move(unit)};
}

void fill_u8_sobel_component_rows(const Image& image, Grad& g, std::size_t row_begin,
                                  std::size_t row_end, std::size_t col_begin, std::size_t col_end) {
  if (image.pixel_type() != mv::core::PixelType::UInt8 || g.w == 0 || g.h == 0 || row_begin >= g.h)
    return;
  if (row_end > g.h) row_end = g.h;
  if (row_begin >= row_end) return;
  if (col_end > g.w) col_end = g.w;
  if (col_begin >= col_end) return;
  if (!g.has_integer_components()) {
    g.gx_i16 = PmrBuffer<std::int16_t>(g.w * g.h, g.memory);
    g.gy_i16 = PmrBuffer<std::int16_t>(g.w * g.h, g.memory);
    g.integer_scale = 0.25;
  }
  mv::imageproc::ImageView view{image};
  for (std::size_t r = row_begin; r < row_end; ++r) {
    const std::size_t previous_row = r == 0 ? 0 : r - 1;
    const std::size_t next_row = r + 1 < g.h ? r + 1 : g.h - 1;
    const auto* top = view.row_as<std::uint8_t>(previous_row);
    const auto* middle = view.row_as<std::uint8_t>(r);
    const auto* bottom = view.row_as<std::uint8_t>(next_row);
    auto write_gradient = [&](std::size_t c, std::size_t left, std::size_t right) {
      const int sx = (top[right] + 2 * middle[right] + bottom[right]) -
                     (top[left] + 2 * middle[left] + bottom[left]);
      const int sy =
          (bottom[left] + 2 * bottom[c] + bottom[right]) - (top[left] + 2 * top[c] + top[right]);
      const auto index = r * g.w + c;
      g.gx_i16[index] = static_cast<std::int16_t>(sx);
      g.gy_i16[index] = static_cast<std::int16_t>(sy);
    };
    if (g.w == 1) {
      write_gradient(0, 0, 0);
      continue;
    }
    std::size_t c = col_begin;
    if (c == 0) {
      write_gradient(0, 0, 1);
      c = 1;
    }
#if MVKIT_SHAPE_HAS_AVX2_KERNEL
    if (simd::cpu_has_avx2()) {
      // 内部请求区间两侧各提供一个真实邻居，行核只写 SIMD 内部；边界及短尾仍由原标量代码处理。
      const auto offset = c - 1;
      const auto end = std::min(col_end, g.w - 1);
      if (c < end)
        c = offset + simd::avx2_kernels().sobel_u8_i16_row(
                         top + offset, middle + offset, bottom + offset,
                         g.gx_i16.data() + r * g.w + offset, g.gy_i16.data() + r * g.w + offset,
                         end - offset + 1);
    } else
#endif
#if MVKIT_SHAPE_HAS_SSE2
    {
      const __m128i zero = _mm_setzero_si128();
      auto load8_u16 = [&](const std::uint8_t* values) {
        return _mm_unpacklo_epi8(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(values)), zero);
      };
      const std::size_t simd_end = col_end < g.w ? col_end : g.w - 1;
      for (; c + 7 < simd_end; c += 8) {
        const __m128i top_left = load8_u16(top + c - 1);
        const __m128i top_center = load8_u16(top + c);
        const __m128i top_right = load8_u16(top + c + 1);
        const __m128i middle_left = load8_u16(middle + c - 1);
        const __m128i middle_right = load8_u16(middle + c + 1);
        const __m128i bottom_left = load8_u16(bottom + c - 1);
        const __m128i bottom_center = load8_u16(bottom + c);
        const __m128i bottom_right = load8_u16(bottom + c + 1);
        const __m128i sx_right =
            _mm_add_epi16(_mm_add_epi16(top_right, bottom_right), _mm_slli_epi16(middle_right, 1));
        const __m128i sx_left =
            _mm_add_epi16(_mm_add_epi16(top_left, bottom_left), _mm_slli_epi16(middle_left, 1));
        const __m128i sy_bottom = _mm_add_epi16(_mm_add_epi16(bottom_left, bottom_right),
                                                _mm_slli_epi16(bottom_center, 1));
        const __m128i sy_top =
            _mm_add_epi16(_mm_add_epi16(top_left, top_right), _mm_slli_epi16(top_center, 1));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(g.gx_i16.data() + r * g.w + c),
                         _mm_sub_epi16(sx_right, sx_left));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(g.gy_i16.data() + r * g.w + c),
                         _mm_sub_epi16(sy_bottom, sy_top));
      }
    }
#endif
    for (; c + 1 < col_end && c + 1 < g.w; ++c)
      write_gradient(c, c - 1, c + 1);
    if (col_end == g.w)
      write_gradient(g.w - 1, g.w - 2, g.w - 1);
    else if (c < col_end)
      write_gradient(c, c - 1, std::min(c + 1, g.w - 1));
  }
}

void ensure_finest_u8_components(const Image& image, Grad& g, const ShapeModel& model,
                                 const std::vector<MatchCandidate>& cand, int max_deformation) {
  if (g.has_integer_components() || image.pixel_type() != mv::core::PixelType::UInt8 ||
      g.w != image.width() || g.h != image.height())
    return;
  if (cand.empty()) return;
  const double radius = model.levels().front().radius;
  double row0 = static_cast<double>(g.h);
  double row1 = 0.0;
  double col0 = static_cast<double>(g.w);
  double col1 = 0.0;
  for (const auto& x : cand) {
    const double pad = std::abs(x.scale) * radius + static_cast<double>(max_deformation) + 12.0;
    row0 = std::min(row0, x.row - pad);
    row1 = std::max(row1, x.row + pad);
    col0 = std::min(col0, x.column - pad);
    col1 = std::max(col1, x.column + pad);
  }
  auto r_begin = static_cast<std::size_t>(std::max(0.0, std::floor(row0)));
  auto r_end = static_cast<std::size_t>(std::min(static_cast<double>(g.h), std::ceil(row1) + 1.0));
  auto c_begin = static_cast<std::size_t>(std::max(0.0, std::floor(col0)));
  auto c_end = static_cast<std::size_t>(std::min(static_cast<double>(g.w), std::ceil(col1) + 1.0));
  const bool large =
      r_end > r_begin && c_end > c_begin && (r_end - r_begin) * (c_end - c_begin) * 2 > g.w * g.h;
  if (large) {
    r_begin = 0;
    r_end = g.h;
    c_begin = 0;
    c_end = g.w;
  } else {
    if (r_begin > 0) --r_begin;
    if (r_end < g.h) ++r_end;
    if (c_begin > 0) --c_begin;
    if (c_end < g.w) ++c_end;
  }
  fill_u8_sobel_component_rows(image, g, r_begin, r_end, c_begin, c_end);
}

GrayLevel downsample_u8(const Image& image, std::pmr::memory_resource* memory,
                        const PyramidRect* region = nullptr,
                        const TimeoutWatch* timeout = nullptr) {
  mv::imageproc::ImageView view{image};
  GrayLevel dst{std::max<std::size_t>(1, image.width() / 2),
                std::max<std::size_t>(1, image.height() / 2), memory};
  dst.pixels = PmrFloatBuffer(dst.w * dst.h, dst.memory);
  const PyramidRect bounds = region ? *region : PyramidRect{0, dst.h, 0, dst.w};
  dst.limited = region != nullptr;
  dst.valid = bounds;
  auto process_rows = [&](mv::runtime::IndexRange rows) {
    for (std::size_t r = rows.begin; r < rows.end; ++r) {
      if (timeout && (r & 31) == 0) timeout->poll();
      const std::size_t r0 = std::min(image.height() - 1, 2 * r);
      const std::size_t r1 = std::min(image.height() - 1, r0 + 1);
      const auto* row0 = view.row_as<std::uint8_t>(r0);
      const auto* row1 = view.row_as<std::uint8_t>(r1);
      float* __restrict out = dst.pixels.data() + r * dst.w;
      std::size_t c = bounds.c0;
#if MVKIT_SHAPE_HAS_SSE2
      // 16 个相邻 u8 扩成 u16 后按 2x2 块相加，得到 8 个平均亮度。
      const __m128i zero = _mm_setzero_si128();
      const __m128i ones = _mm_set1_epi16(1);
      const __m128 quarter = _mm_set1_ps(0.25F);
      for (; c + 8 <= bounds.c1 && 2 * c + 15 < image.width(); c += 8) {
        const std::size_t c0 = 2 * c;
        const __m128i top16 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row0 + c0));
        const __m128i bot16 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row1 + c0));
        const __m128i top_lo = _mm_unpacklo_epi8(top16, zero);
        const __m128i top_hi = _mm_unpackhi_epi8(top16, zero);
        const __m128i bot_lo = _mm_unpacklo_epi8(bot16, zero);
        const __m128i bot_hi = _mm_unpackhi_epi8(bot16, zero);
        const __m128i sum_lo = _mm_madd_epi16(_mm_add_epi16(top_lo, bot_lo), ones);
        const __m128i sum_hi = _mm_madd_epi16(_mm_add_epi16(top_hi, bot_hi), ones);
        _mm_storeu_ps(out + c, _mm_mul_ps(_mm_cvtepi32_ps(sum_lo), quarter));
        _mm_storeu_ps(out + c + 4, _mm_mul_ps(_mm_cvtepi32_ps(sum_hi), quarter));
      }
#endif
      for (; c < bounds.c1; ++c) {
        const std::size_t c0 = std::min(image.width() - 1, 2 * c);
        const std::size_t c1 = std::min(image.width() - 1, c0 + 1);
        out[c] = 0.25F * static_cast<float>(row0[c0] + row0[c1] + row1[c0] + row1[c1]);
      }
    }
  };
  if (region)
    process_rows({bounds.r0, bounds.r1});
  else
    mv::imageproc::ExecutionContext::for_each_partition(
        dst.h, image.width() * image.height(), mv::imageproc::ExecutionContext::kFilterParallelWork,
        process_rows, uniform_row_partitions(image.width() * image.height()));
  return dst;
}

GradientPyramid gradient_pyramid(const Image& image, const ShapeModel& model, std::size_t levels,
                                 std::size_t finest, std::pmr::memory_resource* memory,
                                 bool use_roi, const TimeoutWatch* timeout) {
  GradientPyramid out(memory);
  out.gradients.reserve(levels);
  out.unit_gradients.reserve(levels);
  out.gray_levels.reserve(levels);
  const bool direct_u8 = image.pixel_type() == mv::core::PixelType::UInt8;
  if (use_roi && direct_u8 && finest == 0 && levels > 1) {
    double r0 = static_cast<double>(image.height()), r1 = -1;
    double c0 = static_cast<double>(image.width()), c1 = -1;
    for (const auto& run : image.domain().runs()) {
      if (run.row < 0 || static_cast<std::size_t>(run.row) >= image.height()) continue;
      r0 = std::min(r0, static_cast<double>(run.row));
      r1 = std::max(r1, static_cast<double>(run.row));
      c0 = std::min(c0, static_cast<double>(run.col_begin));
      c1 = std::max(c1, static_cast<double>(run.col_end));
    }
    if (r0 <= r1 && c0 <= c1) {
      out.regions.resize(levels);
      std::size_t w = image.width(), h = image.height();
      std::pmr::vector<std::pair<std::size_t, std::size_t>> sizes(memory);
      for (std::size_t i = 0; i < levels; ++i) {
        sizes.emplace_back(w, h);
        const double scale = std::ldexp(1.0, static_cast<int>(i));
        // 刚性候选在各细化层保持域内；回传边界前包含旋转不变模型半径、
        // 既有延迟梯度 padding(8)、舍入及 Sobel 支撑。
        const double pad = model.levels()[i].radius + 12.0;
        out.regions[i] = {static_cast<std::size_t>(std::clamp(std::floor(r0 / scale - pad), 0.0,
                                                              static_cast<double>(h))),
                          static_cast<std::size_t>(std::clamp(std::ceil(r1 / scale + pad) + 1, 0.0,
                                                              static_cast<double>(h))),
                          static_cast<std::size_t>(std::clamp(std::floor(c0 / scale - pad), 0.0,
                                                              static_cast<double>(w))),
                          static_cast<std::size_t>(std::clamp(std::ceil(c1 / scale + pad) + 1, 0.0,
                                                              static_cast<double>(w)))};
        w = std::max<std::size_t>(1, w / 2);
        h = std::max<std::size_t>(1, h / 2);
      }
      for (std::size_t i = levels - 1; i > 1; --i) {
        const auto& next = out.regions[i];
        auto& prev = out.regions[i - 1];
        prev.r0 = std::min(prev.r0, 2 * next.r0);
        prev.c0 = std::min(prev.c0, 2 * next.c0);
        prev.r1 = std::max(prev.r1, std::min(sizes[i - 1].second, 2 * next.r1));
        prev.c1 = std::max(prev.c1, std::min(sizes[i - 1].first, 2 * next.c1));
      }
      const auto& first = out.regions[1];
      if (static_cast<double>((first.r1 - first.r0) * (first.c1 - first.c0)) >
          0.65 * sizes[1].first * sizes[1].second)
        out.regions.clear();
    }
  }
  auto region = [&](std::size_t i) -> const PyramidRect* {
    return out.regions.empty() ? nullptr : &out.regions[i];
  };
  GrayLevel gray = direct_u8 ? (levels > 1 ? downsample_u8(image, memory, region(1), timeout)
                                           : GrayLevel{0, 0, memory})
                             : to_gray(image, memory);
  for (std::size_t i = 0; i < levels; ++i) {
    if (timeout) timeout->poll();
    const double min_magnitude =
        model.min_contrast() / std::max(1.0, model.levels()[i].pyramid_scale);
    const bool keep_components = i == finest;
    const bool keep_unit = i != finest || finest + 1 == levels;
    const bool coarsest_level = i + 1 == levels;
    const bool defer_unit =
        keep_unit && !keep_components && !coarsest_level && !(finest + 1 == levels);
    if (direct_u8 && i == 0 && keep_components && !keep_unit) {
      out.gradients.emplace_back(image.width(), image.height(), memory);
      out.unit_gradients.emplace_back(image.width(), image.height(), memory, false);
      out.gray_levels.emplace_back(0, 0, memory);
      continue;
    }
    if (defer_unit) {
      // 中间层单位梯度只在金字塔精化碰到候选时按行带补算。
      out.gradients.emplace_back(gray.w, gray.h, memory);
      out.unit_gradients.emplace_back(gray.w, gray.h, memory, false);
      out.gray_levels.push_back(std::move(gray));
      if (i + 1 < levels) gray = downsample(out.gray_levels.back(), memory, region(i + 1), timeout);
      continue;
    }
    auto level = direct_u8 && i == 0
                     ? gradient_u8(image, min_magnitude, keep_components, keep_unit, memory)
                     : gradient(gray, min_magnitude, keep_components, keep_unit, memory);
    out.gradients.push_back(std::move(level.first));
    out.unit_gradients.push_back(std::move(level.second));
    out.gray_levels.emplace_back(0, 0, memory);
    if (i + 1 < levels && !(direct_u8 && i == 0))
      gray = downsample(gray, memory, region(i + 1), timeout);
  }
  return out;
}

}  // namespace matcher_detail
}  // namespace mv::shape_matching
