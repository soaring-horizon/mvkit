#include <shape_matching/operators.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

#include <core/exception.hpp>
#include <core/value.hpp>
#include <runtime/env.hpp>
#include <runtime/execution/execution_context.hpp>
#include <runtime/memory/scratch_arena.hpp>

#include "coarse_search.hpp"
#include "overlap_select.hpp"
#include "pyramid.hpp"
#include "subpixel_refine.hpp"

namespace mv::shape_matching {
namespace {

using namespace matcher_detail;
using mv::core::Exception;
using mv::core::Image;
using mv::core::Status;
using mv::core::Tuple;
using mv::core::TupleKind;
using mv::core::ValueKind;

bool tuple_is(std::string_view s, const Tuple& t) {
  return t.size() == 1 && t.kind() == TupleKind::String && t.string_view() == s;
}

std::int64_t as_level_number(const Tuple& t, std::size_t index) {
  if (t.kind() == TupleKind::Int64) return t.as_int64(index);
  if (t.kind() == TupleKind::Real64)
    return static_cast<std::int64_t>(std::llround(t.as_real64(index)));
  if (t.kind() == TupleKind::Mixed) {
    const auto item = t.at(index);
    if (item.kind() == ValueKind::Int64) return item.as_int64();
    if (item.kind() == ValueKind::Real64)
      return static_cast<std::int64_t>(std::llround(item.as_real64()));
  }
  throw Exception(Status::InvalidArgument, "find_shape_model",
                  "num_levels values must be integers");
}

SearchLevels parse_search_levels(const Tuple& t, std::size_t available) {
  SearchLevels levels{available - 1, 0};
  if (t.empty() || tuple_is("auto", t) ||
      (t.kind() == TupleKind::Int64 && t.size() == 1 && t.as_int64() == 0)) {
    return levels;
  }
  if (t.size() == 1) {
    const auto n = as_level_number(t, 0);
    if (n < 0)
      throw Exception(Status::InvalidArgument, "find_shape_model",
                      "num_levels must be nonnegative");
    if (n == 0) return levels;
    const auto used = std::min(available, static_cast<std::size_t>(n));
    return SearchLevels{used - 1, 0};
  }
  if (t.size() == 2) {
    const auto highest = as_level_number(t, 0);
    const auto lowest = as_level_number(t, 1);
    if (highest < 1 || lowest < 1 || highest < lowest) {
      throw Exception(Status::InvalidArgument, "find_shape_model",
                      "num_levels tuple must be [highest, lowest] with 1-based levels");
    }
    const auto coarsest = std::min(available, static_cast<std::size_t>(highest)) - 1;
    const auto finest = std::min(available, static_cast<std::size_t>(lowest)) - 1;
    if (coarsest < finest) {
      throw Exception(Status::InvalidArgument, "find_shape_model",
                      "num_levels highest must not be finer than lowest");
    }
    return SearchLevels{coarsest, finest};
  }
  throw Exception(Status::InvalidArgument, "find_shape_model",
                  "num_levels must be auto, 0, N or [highest, lowest]");
}

bool intersect_angle(double start, double extent, double model_start, double model_extent,
                     double* out_start, double* out_extent) {
  const double a = std::max(start, model_start);
  const double b = std::min(start + extent, model_start + model_extent);
  if (b + 1e-12 < a) return false;
  *out_start = a;
  *out_extent = std::max(0.0, b - a);
  return true;
}

bool intersect_scale(double smin, double smax, double model_min, double model_max, double* out_min,
                     double* out_max) {
  *out_min = std::max(smin, model_min);
  *out_max = std::min(smax, model_max);
  return *out_min <= *out_max + 1e-12;
}

struct PreparedShapeQuery {
  const ShapeModel* model{};
  std::unique_ptr<mv::runtime::ExecutionContext> timed;
  std::unique_ptr<Grad> fine;
  std::vector<MatchCandidate> candidates;
  std::optional<mv::core::Region> search_domain;
  SubPixelSpec spec;
  std::size_t finest{};
  double scale_min{1}, scale_max{1}, min_score{};
  bool scaled{};
};

struct MultiQueryCache {
  mv::runtime::ScratchArena scratch;
  std::unique_ptr<GradientPyramid> pyramid;
  std::unique_ptr<Grad> full_components;
  std::vector<std::unique_ptr<Grad>> intermediate_components;
  bool no_directions{};
  bool share_components{true};
  std::size_t coarsest{}, finest{};
  double min_contrast{};
};

unsigned shape_radix_trial_sort_requested() noexcept {
  const auto* value = mv::runtime::getenv_or_null("MVKIT_SHAPE_RADIX_TRIAL_SORT");
  if (!value) return 2;
  const std::string_view mode(value);
  if (mode == "1") return 1;
  if (mode == "rank") return 2;
  return 0;
}

std::vector<MatchCandidate> find_impl(const Image& image, const ShapeModel& model, double astart,
                                      double aextent, double smin, double smax, double min_score,
                                      std::int64_t num_matches, double max_overlap,
                                      const SubPixelSpec& spec, const SearchLevels& levels,
                                      double greediness, bool scaled, double timeout_ms,
                                      bool allow_window = true, MultiQueryCache* cache = nullptr,
                                      std::vector<PreparedShapeQuery>* pending = nullptr,
                                      const unsigned* prepared_radix_trial_sort = nullptr) {
  if (image.empty() || model.empty()) {
    throw Exception(Status::InvalidArgument, "find_shape_model", "image/model must not be empty");
  }
  if (min_score < 0 || min_score > 1 || num_matches < 0 || max_overlap < 0 || max_overlap > 1 ||
      greediness < 0 || greediness > 1) {
    throw Exception(Status::InvalidArgument, "find_shape_model", "invalid search parameter");
  }
  double search_start = astart;
  double search_extent = aextent;
  if (!intersect_angle(astart, aextent, model.angle_start(), model.angle_extent(), &search_start,
                       &search_extent)) {
    return {};
  }
  double search_smin = smin;
  double search_smax = smax;
  if (scaled) {
    if (smin > smax)
      throw Exception(Status::InvalidArgument, "find_scaled_shape_model", "invalid scale range");
    if (!intersect_scale(smin, smax, model.scale_min(), model.scale_max(), &search_smin,
                         &search_smax))
      return {};
  }
  if (!pending && allow_window && model.is_xld_model() && image.has_reduced_domain() &&
      image.pixel_type() == mv::core::PixelType::UInt8 && levels.finest == 0 &&
      spec.max_deformation == 0 && !model.border_shape_models() &&
      mv::runtime::getenv_or_null("MVKIT_SHAPE_FULL_PYRAMID") == nullptr) {
    const auto domain = image.domain();
    const auto bounds = domain.bounding_box();
    if (bounds) {
      const auto phase = static_cast<std::int64_t>(model.levels()[levels.coarsest].pyramid_scale);
      double pad = 0;
      for (std::size_t i = 0; i <= levels.coarsest; ++i)
        pad = std::max(pad,
                       (model.levels()[i].radius * std::max(1.0, search_smax) + (i == 0 ? 12 : 3)) *
                           model.levels()[i].pyramid_scale);
      const auto start = [&](std::int64_t v) {
        return static_cast<std::int64_t>(std::max(0.0, std::floor((v - pad) / phase) * phase));
      };
      const auto end = [&](std::int64_t v, std::size_t size) {
        return static_cast<std::int64_t>(
            std::min(double(size), std::ceil((v + pad + 1) / phase) * phase));
      };
      const auto r0 = start(bounds->row_min), c0 = start(bounds->col_min);
      const auto r1 = end(bounds->row_max, image.height()),
                 c1 = end(bounds->col_max, image.width());
      if (r1 > r0 && c1 > c0 &&
          double(r1 - r0) * double(c1 - c0) < .35 * image.width() * image.height()) {
        // 只读零复制窗口原点对齐粗晶格，各层保留模型/梯度/细化 halo，
        // 人工边界不能影响可达模型样本；不使用查询数据缓存。
        auto owner = std::make_shared<Image>(image);
        auto* pixels = const_cast<std::uint8_t*>(static_cast<const std::uint8_t*>(image.data())) +
                       static_cast<std::size_t>(r0) * image.stride() + static_cast<std::size_t>(c0);
        auto window =
            Image::wrap(static_cast<std::size_t>(c1 - c0), static_cast<std::size_t>(r1 - r0),
                        mv::core::PixelType::UInt8, pixels, image.stride(), owner)
                .reduce_domain(domain.shifted(-r0, -c0));
        auto matches = find_impl(window, model, astart, aextent, smin, smax, min_score, num_matches,
                                 max_overlap, spec, levels, greediness, scaled, timeout_ms, false);
        for (auto& match : matches) {
          match.row += r0;
          match.column += c0;
        }
        return matches;
      }
    }
  }
  const unsigned radix_trial_sort =
      prepared_radix_trial_sort ? *prepared_radix_trial_sort : shape_radix_trial_sort_requested();
  std::unique_ptr<mv::runtime::ExecutionContext> timed;
  TimeoutWatch timeout;
  const double effective_timeout = timeout_ms > 0 ? timeout_ms : model.timeout_ms();
  if (effective_timeout > 0) {
    using Clock = std::chrono::steady_clock;
    const auto now = Clock::now();
    const auto available = Clock::time_point::max() - now;
    const double maximum_ms = std::chrono::duration<double, std::milli>(available).count();
    const double rounded_ms = std::round(effective_timeout);
    const auto deadline = rounded_ms >= maximum_ms
                              ? Clock::time_point::max()
                              : now + std::chrono::duration_cast<Clock::duration>(
                                          std::chrono::duration<double, std::milli>(rounded_ms));
    timed = std::make_unique<mv::runtime::ExecutionContext>(deadline);
    timeout.context = timed.get();
  }
  ShapeSearchDiagnostics diagnostics_storage;
  ShapeSearchDiagnostics* diagnostics =
      mv::runtime::getenv_or_null("MVKIT_SHAPE_DIAGNOSTICS") ? &diagnostics_storage : nullptr;
  mv::runtime::ScratchArena scratch;
  const auto gradient_begin =
      diagnostics ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
  const bool reuse = cache && !image.has_reduced_domain() && cache->pyramid &&
                     cache->coarsest == levels.coarsest && cache->finest == levels.finest &&
                     cache->min_contrast == model.min_contrast();
  std::unique_ptr<GradientPyramid> local_pyramid;
  if (!reuse) {
    auto prepared = std::make_unique<GradientPyramid>(
        gradient_pyramid(image, model, levels.coarsest + 1, levels.finest,
                         cache ? cache->scratch.resource() : scratch.resource(),
                         image.has_reduced_domain() && !scaled && spec.max_deformation == 0 &&
                             !model.border_shape_models() &&
                             mv::runtime::getenv_or_null("MVKIT_SHAPE_FULL_PYRAMID") == nullptr,
                         &timeout));
    if (cache) {
      cache->intermediate_components.clear();
      const auto& unit = prepared->unit_gradients[levels.coarsest];
      cache->no_directions = true;
      for (std::size_t i = 0; i < unit.nx.size(); ++i)
        if (unit.nx[i] != 0 || unit.ny[i] != 0) {
          cache->no_directions = false;
          break;
        }
      cache->pyramid = std::move(prepared);
      cache->coarsest = levels.coarsest;
      cache->finest = levels.finest;
      cache->min_contrast = model.min_contrast();
    } else
      local_pyramid = std::move(prepared);
  }
  auto& pyramid = cache ? *cache->pyramid : *local_pyramid;
  if (reuse)
    for (std::size_t i = 0; i < levels.coarsest; ++i) {
      if (i == levels.finest && (i != 0 || image.pixel_type() != mv::core::PixelType::UInt8))
        continue;
      // 每模型重建候选局部 band。
      const auto w = pyramid.gradients[i].w, h = pyramid.gradients[i].h;
      pyramid.gradients[i] = Grad{w, h, cache->scratch.resource()};
      pyramid.unit_gradients[i] = UnitGrad{w, h, cache->scratch.resource(), false};
    }
  if (!pyramid.regions.empty() && mv::runtime::getenv_or_null("MVKIT_SHAPE_VERIFY_ROI_PYRAMID")) {
    auto reference = gradient_pyramid(image, model, levels.coarsest + 1, levels.finest,
                                      scratch.resource(), false, &timeout);
    for (std::size_t i = 1; i < pyramid.regions.size(); ++i) {
      const auto& box = pyramid.regions[i];
      const auto& gray = pyramid.gray_levels[i];
      const auto& ref_gray = reference.gray_levels[i];
      const auto& unit = pyramid.unit_gradients[i];
      const auto& ref_unit = reference.unit_gradients[i];
      auto ur0 = box.r0, ur1 = box.r1, uc0 = box.c0, uc1 = box.c1;
      GrayLevel layout(unit.w, unit.h, scratch.resource());
      layout.limited = true;
      layout.valid = box;
      const bool have_unit_area = clip_sobel_to_gray(layout, ur0, ur1, uc0, uc1);
      for (auto r = box.r0; r < box.r1; ++r) {
        timeout.poll();
        for (auto c = box.c0; c < box.c1; ++c) {
          if (!gray.pixels.empty() &&
              gray.pixels[r * gray.w + c] != ref_gray.pixels[r * gray.w + c])
            throw std::logic_error("ROI pyramid gray mismatch");
          if (unit.has_unit() && have_unit_area && r >= ur0 && r < ur1 && c >= uc0 && c < uc1 &&
              (unit.nx[r * unit.w + c] != ref_unit.nx[r * unit.w + c] ||
               unit.ny[r * unit.w + c] != ref_unit.ny[r * unit.w + c]))
            throw std::logic_error("ROI pyramid unit mismatch");
        }
      }
    }
  }
  if (diagnostics && !pyramid.regions.empty())
    for (std::size_t i = 1; i < pyramid.regions.size(); ++i) {
      const auto& box = pyramid.regions[i];
      std::fprintf(stderr, "mvkit_roi_pyramid level=%zu pixels=%zu total=%zu\n", i,
                   (box.r1 - box.r0) * (box.c1 - box.c0),
                   pyramid.gradients[i].w * pyramid.gradients[i].h);
    }
  auto& gp = pyramid.gradients;
  if (diagnostics)
    diagnostics->gradient_us = elapsed_us(gradient_begin, std::chrono::steady_clock::now());
  if (pending && cache && cache->no_directions && min_score > 0) {
    PreparedShapeQuery query;
    query.model = &model;
    pending->push_back(std::move(query));
    return {};
  }
  constexpr std::size_t max_candidate_limit = 300;
  constexpr std::size_t candidate_multiplier = 6;
  const bool exhaustive_refinement =
      !pending && greediness == 0 && spec.mode != SubPixelSpec::Mode::None;
  const std::size_t minimum_candidate_limit = model.is_xld_model() ? 32u : 6u;
  // With zero greediness, the same bounded pool supports either top-K or all
  // matches. A greedy query can still narrow its coarse search beam.
  const std::size_t candidate_limit =
      num_matches > 0 && !exhaustive_refinement
          ? std::max(minimum_candidate_limit,
                     candidate_multiplier *
                         static_cast<std::size_t>(std::min<std::int64_t>(
                             num_matches, max_candidate_limit / candidate_multiplier)))
          : max_candidate_limit;
  // 亚像素评分会改变候选顺序。启用精化时，必须搜索完整角度网格。
  const bool phased =
      !pending && spec.mode == SubPixelSpec::Mode::None && num_matches == 1 && greediness > 0 &&
      levels.finest == 0 && levels.coarsest > 0 &&
      search_extent > model.angle_step() * model.levels()[levels.coarsest].pyramid_scale &&
      image.pixel_type() == mv::core::PixelType::UInt8 &&
      model.metric() == ShapeMetric::UsePolarity && !model.border_shape_models() &&
      spec.max_deformation == 0 && !scaled;
  for (int attempt = 0; attempt < (phased ? 2 : 1); ++attempt) {
    if (attempt != 0) {
      // 灰度金字塔及完整粗梯度可复用，较低层梯度只在先前候选周围填充。
      for (std::size_t i = 0; i < levels.coarsest; ++i) {
        const auto w = gp[i].w, h = gp[i].h;
        gp[i] = Grad{w, h, scratch.resource()};
        pyramid.unit_gradients[i] = UnitGrad{w, h, scratch.resource(), false};
      }
    }
    const auto phase =
        !phased ? CoarseAnglePhase::Full
                : (attempt == 0 ? CoarseAnglePhase::Primary : CoarseAnglePhase::Complementary);
    if (pending && cache && cache->share_components && levels.finest == 0 &&
        image.pixel_type() == mv::core::PixelType::UInt8) {
      if (!cache->full_components) {
        cache->full_components =
            std::make_unique<Grad>(image.width(), image.height(), cache->scratch.resource());
        fill_u8_sobel_component_rows(image, *cache->full_components, 0, image.height(), 0,
                                     image.width());
      }
      auto& g = gp[0];
      g.gx_i16 = PmrBuffer<std::int16_t>::borrow(cache->full_components->gx_i16);
      g.gy_i16 = PmrBuffer<std::int16_t>::borrow(cache->full_components->gy_i16);
      g.integer_scale = cache->full_components->integer_scale;
      g.complete_owner = cache->full_components.get();
#if MVKIT_SHAPE_HAS_AVX2_KERNEL
      if (!image.has_reduced_domain() && simd::cpu_has_avx2() && spec.max_deformation == 0 &&
          !model.border_shape_models()) {
        cache->intermediate_components.resize(levels.coarsest);
        for (std::size_t i = 1; i < levels.coarsest; ++i) {
          auto& complete = cache->intermediate_components[i];
          const auto& gray = pyramid.gray_levels[i];
          if (!complete) {
            complete = std::make_unique<Grad>(gray.w, gray.h, cache->scratch.resource());
            complete->gx_i16 = PmrBuffer<std::int16_t>(gray.w * gray.h, cache->scratch.resource());
            complete->gy_i16 = PmrBuffer<std::int16_t>(gray.w * gray.h, cache->scratch.resource());
            complete->integer_scale = .25;
            fill_float_gray_i16_rows(gray, *complete, 0, gray.h, 0, gray.w);
          }
          gp[i].gx_i16 = PmrBuffer<std::int16_t>::borrow(complete->gx_i16);
          gp[i].gy_i16 = PmrBuffer<std::int16_t>::borrow(complete->gy_i16);
          gp[i].integer_scale = complete->integer_scale;
          gp[i].complete_owner = complete.get();
        }
      }
#endif
    }
    auto cand = coarse_to_fine(image, pyramid, model, search_start, search_extent, search_smin,
                               search_smax, min_score, levels, greediness, scaled,
                               spec.max_deformation, candidate_limit, timeout, diagnostics,
                               scratch.resource(), phase, pending != nullptr, radix_trial_sort);
    if (pending) {
      if (cand.empty() && phased && attempt == 0) continue;
      PreparedShapeQuery query;
      query.model = &model;
      query.spec = spec;
      query.finest = levels.finest;
      if (image.has_reduced_domain()) query.search_domain = image.domain();
      query.scale_min = search_smin;
      query.scale_max = search_smax;
      query.scaled = scaled;
      query.min_score = min_score;
      query.timed = std::move(timed);
      query.candidates = std::move(cand);
      query.fine = std::make_unique<Grad>(std::move(gp[levels.finest]));
      if (diagnostics)
        std::fprintf(stderr,
                     "multi stages gradient=%.3f coarse=%.3f refine=%.3f generate=%.3f score=%.3f "
                     "dedup=%.3f final=%.3f candidates=%zu\n",
                     diagnostics->gradient_us, diagnostics->coarse_us, diagnostics->refine_us,
                     diagnostics->refine_generate_us, diagnostics->refine_score_us,
                     diagnostics->refine_dedup_us, diagnostics->final_score_us,
                     query.candidates.size());
      pending->push_back(std::move(query));
      if (cache && levels.finest == levels.coarsest) cache->pyramid.reset();
      return {};
    }
    std::vector<MatchCandidate> out;
    const auto output_begin =
        diagnostics ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const auto& fine_grad = gp[levels.finest];
    const auto score = shape_final_scorer(fine_grad, model, levels.finest, spec.max_deformation);
    const auto domain = image.has_reduced_domain() ? std::optional{image.domain()} : std::nullopt;
    const auto* search_domain = domain ? &*domain : nullptr;
    out.reserve(cand.size());
    for (auto pose : cand) {
      timeout.poll();
      if (refine_shape_candidate(fine_grad, model, levels.finest, spec, search_smin, search_smax,
                                 scaled, min_score, search_domain, score, pose))
        out.push_back(pose);
    }
    // Refine the retained candidate pool before assigning match slots. Keep all
    // geometry in pixel-center coordinates until after overlap suppression.
    std::sort(out.begin(), out.end(), better_match);
    const auto limit =
        num_matches == 0 ? out.size() : std::min(out.size(), static_cast<std::size_t>(num_matches));
    if (out.size() > 1 && limit > 1 && max_overlap < 1.0)
      suppress_overlapping_matches(out, model, max_overlap, limit, timeout);
    else
      out.resize(limit);
    for (auto& pose : out)
      pose = apply_halcon_affine(pose);
    if (diagnostics)
      diagnostics->output_us += elapsed_us(output_begin, std::chrono::steady_clock::now());
    if (out.empty() && phased && attempt == 0) continue;
    if (diagnostics) {
      std::fprintf(stderr, "mvkit_shape_selection candidates=%zu results=%zu elapsed_us=%.3f\n",
                   cand.size(), out.size(), diagnostics->output_us);
      std::fprintf(stderr,
                   "mvkit_shape_refine_stages prepare_us=%.3f generate_us=%.3f score_us=%.3f "
                   "dedup_us=%.3f\n",
                   diagnostics->refine_prepare_us, diagnostics->refine_generate_us,
                   diagnostics->refine_score_us, diagnostics->refine_dedup_us);
      std::fprintf(stderr,
                   "mvkit_shape_diag gradient_us=%.3f unit_us=%.3f coarse_us=%.3f "
                   "refine_us=%.3f final_us=%.3f output_us=%.3f coarse_eval=%zu "
                   "coarse_scored=%zu coarse_accept=%zu refine_eval=%zu refine_accept=%zu "
                   "final=%zu\n",
                   diagnostics->gradient_us, diagnostics->unit_gradient_us, diagnostics->coarse_us,
                   diagnostics->refine_us, diagnostics->final_score_us, diagnostics->output_us,
                   diagnostics->coarse_evaluated, diagnostics->coarse_scored,
                   diagnostics->coarse_accepted, diagnostics->refine_evaluated,
                   diagnostics->refine_accepted, diagnostics->final_candidates);
      std::fprintf(stderr, "mvkit_shape_invert generated=%zu verified095=%zu\n",
                   diagnostics->invert_generated, diagnostics->invert_verified);
    }
    return out;
  }
  return {};
}
}  // namespace

std::vector<MatchCandidate> find_shape_model(const Image& image, const ShapeModel& model,
                                             double angle_start, double angle_extent,
                                             double min_score, std::int64_t num_matches,
                                             double max_overlap, const Tuple& sub_pixel,
                                             const Tuple& num_levels, double greediness,
                                             double timeout_ms) {
  if (model.kind() != ShapeModelKind::Rigid) {
    throw Exception(Status::InvalidArgument, "find_shape_model", "model is not rigid");
  }
  return find_impl(image, model, angle_start, angle_extent, 1, 1, min_score, num_matches,
                   max_overlap, parse_sub_pixel(sub_pixel),
                   parse_search_levels(num_levels, model.levels().size()), greediness, false,
                   timeout_ms);
}

std::vector<MatchCandidate> find_scaled_shape_model(const Image& image, const ShapeModel& model,
                                                    double angle_start, double angle_extent,
                                                    double scale_min, double scale_max,
                                                    double min_score, std::int64_t num_matches,
                                                    double max_overlap, const Tuple& sub_pixel,
                                                    const Tuple& num_levels, double greediness,
                                                    double timeout_ms) {
  if (model.kind() != ShapeModelKind::IsotropicScale) {
    throw Exception(Status::InvalidArgument, "find_scaled_shape_model", "model is not scaled");
  }
  return find_impl(image, model, angle_start, angle_extent, scale_min, scale_max, min_score,
                   num_matches, max_overlap, parse_sub_pixel(sub_pixel),
                   parse_search_levels(num_levels, model.levels().size()), greediness, true,
                   timeout_ms);
}

std::vector<MatchCandidate> find_model(const Image& image, const ShapeModel& model,
                                       const SearchParameters& p) {
  return find_impl(
      image, model, p.angle_start, p.angle_extent, p.scale_min, p.scale_max, p.min_score,
      p.num_matches, p.max_overlap,
      SubPixelSpec{static_cast<SubPixelSpec::Mode>(p.subpixel), p.max_deformation},
      SearchLevels{p.coarsest, p.finest}, p.greediness,
      (p.scale_search < 0 ? model.kind() == ShapeModelKind::IsotropicScale : p.scale_search != 0),
      p.timeout_ms);
}

std::vector<matching::Match<MatchCandidate>> find_models(
    const Image& image, std::span<const ShapeModel* const> models,
    std::span<const SearchParameters> options, matching::Selection selection,
    std::span<const Image* const> model_images) {
  if (model_images.empty() && models.size() == 1 && image.has_reduced_domain() &&
      image.pixel_type() == mv::core::PixelType::UInt8 && options[0].finest == 0 &&
      options[0].max_deformation == 0 && !models[0]->border_shape_models() &&
      models[0]->kind() == ShapeModelKind::Rigid &&
      !mv::runtime::getenv_or_null("MVKIT_SHAPE_FULL_PYRAMID")) {
    const auto domain = image.domain();
    const auto bounds = domain.bounding_box();
    if (bounds) {
      const auto phase = models[0]->levels()[options[0].coarsest].pyramid_scale;
      double pad = 0;
      for (std::size_t i = 0; i <= options[0].coarsest; ++i)
        pad = std::max(pad, (models[0]->levels()[i].radius + (i == 0 ? 12 : 3)) *
                                models[0]->levels()[i].pyramid_scale);
      const auto start = [&](std::int64_t v) {
        return std::int64_t(std::max(0., std::floor((v - pad) / phase) * phase));
      };
      const auto end = [&](std::int64_t v, std::size_t size) {
        return std::int64_t(std::min(double(size), std::ceil((v + pad + 1) / phase) * phase));
      };
      const auto r0 = start(bounds->row_min), c0 = start(bounds->col_min),
                 r1 = end(bounds->row_max, image.height()),
                 c1 = end(bounds->col_max, image.width());
      if (r1 > r0 && c1 > c0 &&
          double(r1 - r0) * double(c1 - c0) < .35 * image.width() * image.height()) {
        auto owner = std::make_shared<Image>(image);
        auto* pixels = const_cast<std::uint8_t*>(static_cast<const std::uint8_t*>(image.data())) +
                       std::size_t(r0) * image.stride() + std::size_t(c0);
        auto window = Image::wrap(std::size_t(c1 - c0), std::size_t(r1 - r0),
                                  mv::core::PixelType::UInt8, pixels, image.stride(), owner)
                          .reduce_domain(domain.shifted(-r0, -c0));
        auto result = find_models(window, models, options, selection);
        for (auto& m : result) {
          m.pose.row += r0;
          m.pose.column += c0;
        }
        return result;
      }
    }
  }
  const unsigned radix_trial_sort = shape_radix_trial_sort_requested();
  MultiQueryCache cache;
  cache.share_components = models.size() > 1;
  std::vector<matching::Match<MatchCandidate>> candidates;
  std::vector<std::unique_ptr<MultiQueryCache>> image_caches;
  if (!model_images.empty()) {
    if (model_images.size() != models.size())
      throw Exception(Status::InvalidArgument, "find_shape_models", "one image per model required");
    for (std::size_t i = 0; i < models.size(); ++i) {
      auto value = std::make_unique<MultiQueryCache>();
      value->share_components = false;
      image_caches.push_back(std::move(value));
    }
  }
  std::vector<PreparedShapeQuery> queries;
  queries.reserve(models.size());
  std::vector<std::size_t> owners;
  const auto same_points = [](auto a, auto b) {
    return a.size() == b.size() &&
           std::equal(a.begin(), a.end(), b.begin(), [](const auto& x, const auto& y) {
             return x.row == y.row && x.column == y.column && x.normal_row == y.normal_row &&
                    x.normal_column == y.normal_column && x.response == y.response;
           });
  };
  const auto equivalent = [&](const ShapeModel& a, const ShapeModel& b) {
    if (&a == &b) return true;
    if (a.kind() != b.kind() || a.metric() != b.metric() || a.is_xld_model() != b.is_xld_model() ||
        a.origin_row() != b.origin_row() || a.origin_column() != b.origin_column() ||
        a.angle_start() != b.angle_start() || a.angle_extent() != b.angle_extent() ||
        a.angle_step() != b.angle_step() || a.scale_min() != b.scale_min() ||
        a.scale_max() != b.scale_max() || a.scale_step() != b.scale_step() ||
        a.min_contrast() != b.min_contrast() ||
        a.border_shape_models() != b.border_shape_models() ||
        a.levels().size() != b.levels().size() ||
        !same_points(a.refinement_points(), b.refinement_points()))
      return false;
    for (std::size_t i = 0; i < a.levels().size(); ++i) {
      const auto& x = a.levels()[i];
      const auto& y = b.levels()[i];
      if (x.pyramid_scale != y.pyramid_scale || x.radius != y.radius ||
          !same_points(x.points, y.points))
        return false;
    }
    return true;
  };
  for (std::size_t i = 0; i < models.size(); ++i) {
    const auto& model = *models[i];
    auto p = options[i];
    std::size_t owner = i;
    if (p.timeout_ms <= 0 && model.timeout_ms() <= 0)
      for (std::size_t j = 0; j < i; ++j)
        if ((model_images.empty() || model_images[j] == model_images[i]) &&
            options[j] == options[i] && models[j]->timeout_ms() <= 0 &&
            equivalent(*models[j], model)) {
          owner = owners[j];
          break;
        }
    owners.push_back(owner);
    if (owner != i) {
      PreparedShapeQuery q;
      q.model = &model;
      queries.push_back(std::move(q));
      for (const auto& pose : queries[owner].candidates)
        candidates.push_back({apply_halcon_affine(pose), i});
      continue;
    }
    if (selection.num_matches >= 0) p.num_matches = selection.num_matches;
    if (selection.max_overlap >= 0 && p.num_matches == 1) p.num_matches = 2;
    (void)find_impl(
        model_images.empty() ? image : *model_images[i], model, p.angle_start, p.angle_extent,
        p.scale_min, p.scale_max, p.min_score, p.num_matches, p.max_overlap,
        SubPixelSpec{static_cast<SubPixelSpec::Mode>(p.subpixel), p.max_deformation},
        SearchLevels{p.coarsest, p.finest}, p.greediness,
        (p.scale_search < 0 ? model.kind() == ShapeModelKind::IsotropicScale : p.scale_search != 0),
        p.timeout_ms, false, model_images.empty() ? &cache : image_caches[i].get(), &queries,
        &radix_trial_sort);
    // 角度/尺度交集为空时在查询准备前返回。
    if (queries.size() == i) {
      PreparedShapeQuery q;
      q.model = &model;
      queries.push_back(std::move(q));
    }
    for (const auto& pose : queries.back().candidates)
      candidates.push_back({apply_halcon_affine(pose), i});
  }
  std::vector<matching::Box> bounds;
  for (const auto* model : models)
    bounds.push_back(model_overlap_box(*model));
  const bool diagnostics = mv::runtime::getenv_or_null("MVKIT_SHAPE_DIAGNOSTICS") != nullptr;
  const auto selection_begin =
      diagnostics ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
  const auto selection_candidates = candidates.size();
  double subpixel_us = 0;
  std::size_t subpixel_calls = 0;
  auto result = matching::select_refined(
      std::move(candidates), options, selection,
      [&](const auto& candidate) {
        auto b = bounds[candidate.model_index];
        auto pose = candidate.pose;
        const double ca = std::cos(pose.angle), sa = std::sin(pose.angle);
        pose.row = pose.row - .5 + .5 * pose.scale * (ca - sa);
        pose.column = pose.column - .5 + .5 * pose.scale * (ca + sa);
        for (auto& p : b) {
          const auto x = p.x, y = p.y;
          p = {pose.column + pose.scale * (ca * x + sa * y),
               pose.row + pose.scale * (-sa * x + ca * y)};
        }
        return b;
      },
      [&](auto& candidate) {
        auto& q = queries[owners[candidate.model_index]];
        TimeoutWatch{q.timed.get()}.poll();
        auto& pose = candidate.pose;
        const double ca = std::cos(pose.angle), sa = std::sin(pose.angle);
        pose.row = pose.row - .5 + .5 * pose.scale * (ca - sa);
        pose.column = pose.column - .5 + .5 * pose.scale * (ca + sa);
        const auto begin = diagnostics ? std::chrono::steady_clock::now()
                                       : std::chrono::steady_clock::time_point{};
        const auto score = shape_final_scorer(*q.fine, *q.model, q.finest, q.spec.max_deformation);
        const bool accepted = refine_shape_candidate(
            *q.fine, *q.model, q.finest, q.spec, q.scale_min, q.scale_max, q.scaled, q.min_score,
            q.search_domain ? &*q.search_domain : nullptr, score, pose);
        if (accepted) pose = apply_halcon_affine(pose);
        if (diagnostics) {
          subpixel_us += elapsed_us(begin, std::chrono::steady_clock::now());
          ++subpixel_calls;
        }
        return accepted;
      });
  if (diagnostics)
    std::fprintf(stderr,
                 "mvkit_shape_multi_selection total_us=%.3f subpixel_us=%.3f subpixel_calls=%zu "
                 "candidates=%zu output=%zu\n",
                 elapsed_us(selection_begin, std::chrono::steady_clock::now()), subpixel_us,
                 subpixel_calls, selection_candidates, result.size());
  return result;
}

}  // namespace mv::shape_matching
