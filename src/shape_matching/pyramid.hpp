#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <memory_resource>
#include <mutex>
#include <utility>
#include <vector>

#if defined(_M_X64) || defined(__x86_64__)
#include <emmintrin.h>
#define MVKIT_SHAPE_HAS_SSE2 1
#else
#define MVKIT_SHAPE_HAS_SSE2 0
#endif
#if MVKIT_SHAPE_HAS_AVX2_KERNEL
#include "gradient_simd.hpp"
#endif

#include <core/exception.hpp>
#include <runtime/execution/execution_context.hpp>
#include <runtime/memory/memory_resource.hpp>
#include <shape_matching/operators.hpp>

#include "coarse_angle_phase.hpp"
#include "direction_evidence.hpp"
#include "discrete_shape_point.hpp"

namespace mv::shape_matching {

struct PreparedShapePose {
  double angle{};
  double scale{1.0};
  std::vector<ShapeModelPoint> points;
  std::vector<DiscreteShapePoint> discrete_points;
  std::pmr::vector<PackedI8ShapePoint> packed_points{mv::runtime::persist_resource()};
  std::array<DiscreteShapePoint, 4> anchor_points{};
  std::size_t anchor_count{};
  double min_row{};
  double max_row{};
  double min_col{};
  double max_col{};
};

struct ShapeSearchPlanKey {
  std::size_t top{};
  std::size_t image_width{};
  double angle_start{};
  double angle_extent{};
  double scale_min{};
  double scale_max{};
  bool scaled{};
  bool continuous_points{};
  CoarseAnglePhase phase{CoarseAnglePhase::Full};

  bool operator==(const ShapeSearchPlanKey& other) const noexcept {
    return top == other.top && image_width == other.image_width &&
           angle_start == other.angle_start && angle_extent == other.angle_extent &&
           scale_min == other.scale_min && scale_max == other.scale_max && scaled == other.scaled &&
           continuous_points == other.continuous_points && phase == other.phase;
  }
};

struct PreparedPointSoA {
  std::vector<float> row, column, nr, nc;
};

struct ShapeModelSearchCache {
  struct Entry {
    bool valid{};
    ShapeSearchPlanKey key;
    std::shared_ptr<const std::vector<PreparedShapePose>> plan;
  };

  std::mutex mutex;
  // 保留两个互补计划热态，负图像以同一模型重复搜索时失败首阶段不能反复逐出自身。
  std::array<Entry, 2> entries;
  std::vector<std::shared_ptr<const PreparedPointSoA>> point_levels;
  std::shared_ptr<const PreparedPointSoA> refinement_points;
  std::shared_ptr<const matching::Box> overlap_box;
};

namespace matcher_detail {

// 中等均匀行遍历限制分派成本；大图保持自适应划分，稀疏 ROI 已执行自身区域。
inline constexpr std::size_t uniform_row_partitions(std::size_t pixels) noexcept {
  return pixels < 4u * 1024u * 1024u ? 8 : 0;
}

template <typename T>
class PmrBuffer {
 public:
  PmrBuffer() = default;

  PmrBuffer(std::size_t size, std::pmr::memory_resource* memory) : size_(size), memory_(memory) {
    if (size_ != 0) {
      data_ = static_cast<T*>(memory_->allocate(size_ * sizeof(T), 32));
      std::uninitialized_default_construct_n(data_, size_);
    }
  }

  ~PmrBuffer() {
    if (data_ && memory_) {
      std::destroy_n(data_, size_);
      memory_->deallocate(data_, size_ * sizeof(T), 32);
    }
  }

  PmrBuffer(const PmrBuffer&) = delete;
  PmrBuffer& operator=(const PmrBuffer&) = delete;

  PmrBuffer(PmrBuffer&& other) noexcept
      : data_(std::exchange(other.data_, nullptr)),
        size_(std::exchange(other.size_, 0)),
        memory_(other.memory_) {}

  PmrBuffer& operator=(PmrBuffer&& other) noexcept {
    if (this == &other) return *this;
    if (data_ && memory_) {
      std::destroy_n(data_, size_);
      memory_->deallocate(data_, size_ * sizeof(T), 32);
    }
    data_ = std::exchange(other.data_, nullptr);
    size_ = std::exchange(other.size_, 0);
    memory_ = other.memory_;
    return *this;
  }

  // 借用 MultiQueryCache 拥有的不可变完整查询分量。
  static PmrBuffer borrow(const PmrBuffer& source) {
    PmrBuffer view;
    view.data_ = source.data_;
    view.size_ = source.size_;
    return view;
  }

  [[nodiscard]] T* data() noexcept { return data_; }

  [[nodiscard]] const T* data() const noexcept { return data_; }

  [[nodiscard]] std::size_t size() const noexcept { return size_; }

  [[nodiscard]] bool empty() const noexcept { return size_ == 0; }

  T& operator[](std::size_t index) noexcept { return data_[index]; }

  const T& operator[](std::size_t index) const noexcept { return data_[index]; }

 private:
  T* data_{};
  std::size_t size_{};
  std::pmr::memory_resource* memory_{};
};

using PmrFloatBuffer = PmrBuffer<float>;

struct PyramidRect {
  std::size_t r0{}, r1{}, c0{}, c1{};
};

struct GrayLevel {
  std::size_t w{};
  std::size_t h{};
  PmrFloatBuffer pixels;
  bool limited{};
  PyramidRect valid{};

  GrayLevel(std::size_t width, std::size_t height, std::pmr::memory_resource* memory)
      : w(width), h(height), memory(memory) {}

  std::pmr::memory_resource* memory{};
};

struct Grad {
  std::size_t w{};
  std::size_t h{};
  std::pmr::vector<float> gx;
  std::pmr::vector<float> gy;
  PmrBuffer<std::int16_t> gx_i16;
  PmrBuffer<std::int16_t> gy_i16;
  PmrBuffer<float> inverse_magnitude;
  PmrBuffer<std::uint32_t> packed_components;
  // 不可变完整分量的非拥有查询视图；仅多模型整图缓冲设置该指针，候选局部 band 不缓存。
  Grad* complete_owner{};
  double integer_scale{1.0};
  std::pmr::memory_resource* memory{};

  Grad(std::size_t width, std::size_t height, std::pmr::memory_resource* mem)
      : w(width), h(height), gx(mem), gy(mem), memory(mem) {}

  [[nodiscard]] bool has_integer_components() const noexcept { return gx_i16.size() != 0; }
};

struct UnitGrad {
  std::size_t w{};
  std::size_t h{};
  PmrFloatBuffer nx;
  PmrFloatBuffer ny;
  std::pmr::memory_resource* memory{};

  UnitGrad(std::size_t width, std::size_t height, std::pmr::memory_resource* mem,
           bool allocate = true)
      : w(width),
        h(height),
        nx(allocate ? width * height : 0, mem),
        ny(allocate ? width * height : 0, mem),
        memory(mem) {}

  void ensure_storage() {
    if (nx.size() != 0 || memory == nullptr || w * h == 0) return;
    nx = PmrFloatBuffer(w * h, memory);
    ny = PmrFloatBuffer(w * h, memory);
  }

  [[nodiscard]] bool has_unit() const noexcept { return nx.size() != 0; }
};

struct GradientPyramid {
  std::vector<Grad> gradients;
  std::vector<UnitGrad> unit_gradients;
  std::vector<GrayLevel> gray_levels;
  std::pmr::vector<PyramidRect> regions;
  // 粗层单位梯度在查询内不可变，多模型/互补单模型阶段使用同一量化及交错平面，
  // 与拥有源数据的金字塔共同保存。
  std::pmr::vector<std::int8_t> coarse_qnx, coarse_qny, coarse_query_pairs;

  explicit GradientPyramid(std::pmr::memory_resource* memory)
      : regions(memory), coarse_qnx(memory), coarse_qny(memory), coarse_query_pairs(memory) {}
};

struct TimeoutWatch {
  mv::runtime::ExecutionContext* context{nullptr};

  void poll() const {
    if (context == nullptr) return;
    switch (context->poll()) {
      case mv::runtime::StopReason::DeadlineExceeded:
        throw mv::core::Exception(mv::core::Status::LimitExceeded, "find_shape_model",
                                  "search timeout elapsed");
      case mv::runtime::StopReason::Cancelled:
        throw mv::core::Exception(mv::core::Status::InvalidState, "find_shape_model",
                                  "search cancelled");
      case mv::runtime::StopReason::None:
        break;
    }
  }
};

struct SearchLevels {
  std::size_t coarsest{0};
  std::size_t finest{0};
};

struct ShapeSearchDiagnostics {
  double gradient_us{};
  double unit_gradient_us{};
  double coarse_us{};
  double refine_us{};
  double final_score_us{};
  double refine_prepare_us{};
  double refine_generate_us{};
  double refine_score_us{};
  double refine_dedup_us{};
  double output_us{};
  std::size_t coarse_evaluated{};
  std::size_t coarse_accepted{};
  std::size_t coarse_scored{};
  std::size_t refine_evaluated{};
  std::size_t refine_accepted{};
  std::size_t final_candidates{};
  std::size_t invert_generated{};
  std::size_t invert_verified{};
};

inline double elapsed_us(std::chrono::steady_clock::time_point begin,
                         std::chrono::steady_clock::time_point end) noexcept {
  return std::chrono::duration<double, std::micro>(end - begin).count();
}

std::shared_ptr<const PreparedPointSoA> prepared_point_soa(const ShapeModel& model,
                                                           std::size_t level,
                                                           bool refinement = false);

bool clip_sobel_to_gray(const GrayLevel& src, std::size_t& r0, std::size_t& r1, std::size_t& c0,
                        std::size_t& c1);

#if MVKIT_SHAPE_HAS_AVX2_KERNEL
inline const float* inverse_magnitude_data(const Grad& g) noexcept {
  return g.complete_owner ? g.complete_owner->inverse_magnitude.data() : nullptr;
}

inline const std::uint32_t* packed_components_data(const Grad& g) noexcept {
  return g.complete_owner ? g.complete_owner->packed_components.data() : nullptr;
}

void maybe_prepare_gradient_caches(Grad& g, std::size_t point_work);
#endif

void ensure_unit_for_candidates(UnitGrad& unit, const GrayLevel& gray, double min_magnitude,
                                double pyramid_scale, double radius,
                                const std::vector<MatchCandidate>& cand, int max_deformation);

void fill_float_gray_i16_rows(const GrayLevel& src, Grad& g, std::size_t row_begin,
                              std::size_t row_end, std::size_t col_begin, std::size_t col_end);

void ensure_i16_from_gray(Grad& g, const GrayLevel& gray, double pyramid_scale, double radius,
                          const std::vector<MatchCandidate>& cand, int max_deformation);

void fill_u8_sobel_component_rows(const mv::core::Image& image, Grad& g, std::size_t row_begin,
                                  std::size_t row_end, std::size_t col_begin = 0,
                                  std::size_t col_end = static_cast<std::size_t>(-1));

void ensure_finest_u8_components(const mv::core::Image& image, Grad& g, const ShapeModel& model,
                                 const std::vector<MatchCandidate>& cand, int max_deformation);

GradientPyramid gradient_pyramid(const mv::core::Image& image, const ShapeModel& model,
                                 std::size_t levels, std::size_t finest,
                                 std::pmr::memory_resource* memory, bool use_roi = false,
                                 const TimeoutWatch* timeout = nullptr);

inline bool sample_components(const Grad& g, double r, double c, double* gx, double* gy,
                              bool bilinear = true) {
  if (r < 0 || c < 0 || r > static_cast<double>(g.h - 1) || c > static_cast<double>(g.w - 1))
    return false;
  if (!bilinear) {
    const auto rr = static_cast<std::size_t>(r + 0.5);
    const auto cc = static_cast<std::size_t>(c + 0.5);
    const auto idx = rr * g.w + cc;
    if (g.has_integer_components()) {
      *gx = g.integer_scale * static_cast<double>(g.gx_i16[idx]);
      *gy = g.integer_scale * static_cast<double>(g.gy_i16[idx]);
    } else {
      *gx = g.gx[idx];
      *gy = g.gy[idx];
    }
    return true;
  }
  // 上方边界保证坐标非负，整数转换等价 floor，避免最内匹配循环两次标量取整。
  const auto r0 = static_cast<std::size_t>(r);
  const auto c0 = static_cast<std::size_t>(c);
  const auto r1 = std::min(r0 + 1, g.h - 1);
  const auto c1 = std::min(c0 + 1, g.w - 1);
  const double fr = r - static_cast<double>(r0);
  const double fc = c - static_cast<double>(c0);
  const double one_minus_fr = 1.0 - fr;
  const double one_minus_fc = 1.0 - fc;
  const auto row0 = r0 * g.w;
  const auto row1 = r1 * g.w;
  auto interp = [&](const auto& v) {
    const double top = one_minus_fc * v[row0 + c0] + fc * v[row0 + c1];
    const double bottom = one_minus_fc * v[row1 + c0] + fc * v[row1 + c1];
    return one_minus_fr * top + fr * bottom;
  };
  if (g.has_integer_components()) {
    *gx = g.integer_scale * interp(g.gx_i16);
    *gy = g.integer_scale * interp(g.gy_i16);
  } else {
    *gx = interp(g.gx);
    *gy = interp(g.gy);
  }
  return true;
}

inline void sample_components_interior(const Grad& g, double r, double c, double* gx, double* gy,
                                       bool bilinear) noexcept {
  if (!bilinear) {
    const auto rr = static_cast<std::size_t>(r + 0.5);
    const auto cc = static_cast<std::size_t>(c + 0.5);
    const auto idx = rr * g.w + cc;
    if (g.has_integer_components()) {
      *gx = g.integer_scale * static_cast<double>(g.gx_i16[idx]);
      *gy = g.integer_scale * static_cast<double>(g.gy_i16[idx]);
    } else {
      *gx = g.gx[idx];
      *gy = g.gy[idx];
    }
    return;
  }
  const auto r0 = static_cast<std::size_t>(r);
  const auto c0 = static_cast<std::size_t>(c);
  const auto r1 = r0 + 1;
  const auto c1 = c0 + 1;
  const double fr = r - static_cast<double>(r0);
  const double fc = c - static_cast<double>(c0);
  const double one_minus_fr = 1.0 - fr;
  const double one_minus_fc = 1.0 - fc;
  const auto row0 = r0 * g.w;
  const auto row1 = r1 * g.w;
  auto interp = [&](const auto& values) {
    const double top = one_minus_fc * values[row0 + c0] + fc * values[row0 + c1];
    const double bottom = one_minus_fc * values[row1 + c0] + fc * values[row1 + c1];
    return one_minus_fr * top + fr * bottom;
  };
  if (g.has_integer_components()) {
    *gx = g.integer_scale * interp(g.gx_i16);
    *gy = g.integer_scale * interp(g.gy_i16);
  } else {
    *gx = interp(g.gx);
    *gy = interp(g.gy);
  }
}

inline bool sample_unit_components(const UnitGrad& g, double r, double c, double* nx,
                                   double* ny) noexcept {
  if (r < 0 || c < 0 || r > static_cast<double>(g.h - 1) || c > static_cast<double>(g.w - 1))
    return false;
  const auto rr = static_cast<std::size_t>(r + 0.5);
  const auto cc = static_cast<std::size_t>(c + 0.5);
  const auto index = rr * g.w + cc;
  *nx = g.nx[index];
  *ny = g.ny[index];
  return true;
}

inline void sample_unit_components_interior(const UnitGrad& g, double r, double c, double* nx,
                                            double* ny) noexcept {
  const auto rr = static_cast<std::size_t>(r + 0.5);
  const auto cc = static_cast<std::size_t>(c + 0.5);
  const auto index = rr * g.w + cc;
  *nx = g.nx[index];
  *ny = g.ny[index];
}

inline void sample_unit_components_interior(const UnitGrad& g, float r, float c, float* nx,
                                            float* ny) noexcept {
  const auto rr = static_cast<std::size_t>(r + 0.5F);
  const auto cc = static_cast<std::size_t>(c + 0.5F);
  const auto index = rr * g.w + cc;
  *nx = g.nx[index];
  *ny = g.ny[index];
}

inline bool sample_unit_components(const UnitGrad& g, float r, float c, float* nx,
                                   float* ny) noexcept {
  if (r < 0.0F || c < 0.0F || r > static_cast<float>(g.h - 1) || c > static_cast<float>(g.w - 1))
    return false;
  sample_unit_components_interior(g, r, c, nx, ny);
  return true;
}

inline bool sample(const Grad& g, double r, double c, double* gx, double* gy, double* mag,
                   bool bilinear = true) {
  if (!sample_components(g, r, c, gx, gy, bilinear)) return false;
  *mag = std::hypot(*gx, *gy);
  return true;
}

}  // namespace matcher_detail
}  // namespace mv::shape_matching
