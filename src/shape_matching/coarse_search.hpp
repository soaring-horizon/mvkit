#pragma once

#include <cstddef>
#include <memory_resource>
#include <span>
#include <vector>

#include <core/image.hpp>
#include <shape_matching/operators.hpp>

#include "coarse_angle_phase.hpp"
#include "pyramid.hpp"

namespace mv::shape_matching::matcher_detail {

std::vector<double> samples(double start, double extent, double step);

#if MVKIT_SHAPE_HAS_AVX2_KERNEL
double score_i16_nearest_components(const Grad& g, float min_mag_squared, const float* prow,
                                    const float* pcol, const float* pnr, const float* pnc,
                                    std::size_t n, float row, float col, float ca, float sa,
                                    float scale, float greediness, float reject_below,
                                    int metric) noexcept;

double score_i16_pre_rotated_components(const Grad& g, float min_mag_squared, const float* off_r,
                                        const float* off_c, const float* nr, const float* nc,
                                        std::size_t n, float row, float col, float greediness,
                                        float reject_below, int metric) noexcept;

double score_i16_bilinear_components(const Grad& g, float min_mag_squared, const float* prow,
                                     const float* pcol, const float* pnr, const float* pnc,
                                     std::size_t n, float row, float col, float ca, float sa,
                                     float scale, float greediness, float reject_below,
                                     int metric) noexcept;
#endif

double score_points(const Grad& g, const ShapeModel& model, std::span<const ShapeModelPoint> pts,
                    double point_radius, double pyramid_scale, double full_row, double full_col,
                    double angle, double scale, double greediness, double reject_below,
                    int max_deformation, bool bilinear = true);

double score_unit_points(const UnitGrad& g, const ShapeModel& model,
                         std::span<const ShapeModelPoint> pts, double point_radius,
                         double pyramid_scale, double full_row, double full_col, double angle,
                         double scale, double greediness, double reject_below, int max_deformation);

double score_pose_level(const Grad& g, const ShapeModel& model, std::size_t level, double full_row,
                        double full_col, double angle, double scale, double greediness,
                        double reject_below, int max_deformation, bool bilinear = true);

std::vector<MatchCandidate> coarse_to_fine(
    const mv::core::Image& image, GradientPyramid& pyramid, const ShapeModel& model, double astart,
    double aextent, double smin, double smax, double min_score, SearchLevels levels,
    double greediness, bool scaled, int max_deformation, std::size_t candidate_limit,
    const TimeoutWatch& timeout, ShapeSearchDiagnostics* diagnostics,
    std::pmr::memory_resource* memory, CoarseAnglePhase phase, bool local_maxima = false,
    unsigned radix_trial_sort = 0);

}  // namespace mv::shape_matching::matcher_detail
