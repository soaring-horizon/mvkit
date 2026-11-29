#pragma once

#include <cstddef>
#include <functional>

#include <core/region.hpp>
#include <core/tuple.hpp>
#include <shape_matching/operators.hpp>

#include "pyramid.hpp"

namespace mv::shape_matching::matcher_detail {

struct SubPixelSpec {
  enum class Mode { None, Interpolation, LeastSquares, LeastSquaresHigh, LeastSquaresVeryHigh };
  Mode mode{Mode::LeastSquares};
  int max_deformation{0};
};

SubPixelSpec parse_sub_pixel(const mv::core::Tuple& t);

MatchCandidate apply_halcon_affine(MatchCandidate candidate);

MatchCandidate refine_subpixel(const Grad& g, const ShapeModel& m, std::size_t level,
                               MatchCandidate x, SubPixelSpec spec, double astep, double sstep,
                               bool scaled, double search_smin, double search_smax);

class ShapeFinalScorer {
 public:
  ShapeFinalScorer(const Grad& grad, const ShapeModel& model, std::size_t level,
                   int max_deformation);

  double operator()(const MatchCandidate& pose, bool bilinear) const;

 private:
  const Grad& grad_;
  const ShapeModel& model_;
  std::size_t level_{};
  int max_deformation_{};
#if MVKIT_SHAPE_HAS_AVX2_KERNEL
  std::shared_ptr<const PreparedPointSoA> points_;
  double divisor_{1.0};
  float minimum_gradient_{};
  double radius_{};
#endif
};

inline ShapeFinalScorer shape_final_scorer(const Grad& grad, const ShapeModel& model,
                                           std::size_t level, int max_deformation) {
  return ShapeFinalScorer(grad, model, level, max_deformation);
}

bool refine_shape_candidate(const Grad& grad, const ShapeModel& model, std::size_t level,
                            const SubPixelSpec& spec, double scale_min, double scale_max,
                            bool scaled, double min_score, const mv::core::Region* domain,
                            const ShapeFinalScorer& score, MatchCandidate& pose);

}  // namespace mv::shape_matching::matcher_detail
