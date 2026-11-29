#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory_resource>
#include <string>

#include <core/exception.hpp>
#include <core/value.hpp>
#include <reconstruction/object_model3d.hpp>
#include <runtime/memory/memory_resource.hpp>

namespace mv::reconstruction::ops_detail {

inline constexpr double kEps = 1e-18;
inline constexpr double kPi = 3.14159265358979323846;
inline constexpr std::size_t kObjectModelParallelWork = 4096;

[[noreturn]] inline void fail(core::Status status, const char* op, const char* message) {
  throw core::Exception(status, op, message);
}

inline void fail_value(const char* op, const char* parameter, const char* message) {
  throw core::Exception(core::Status::InvalidArgument, core::ErrorCode::InvalidValue, op, parameter,
                        -1, message);
}

inline bool point_valid(const ObjectModel3DData& model, std::size_t index) {
  return model.valid.empty() || model.valid[index] != 0U;
}

inline std::size_t valid_count(const ObjectModel3DData& model) {
  if (model.valid.empty()) return model.points.size();
  return static_cast<std::size_t>(
      std::count_if(model.valid.begin(), model.valid.end(), [](std::uint8_t v) {
        return v != 0U;
      }));
}

inline double length3(const Point3d& p) {
  return std::sqrt(p.x * p.x + p.y * p.y + p.z * p.z);
}

inline Point3d sub(const Point3d& a, const Point3d& b) {
  return {a.x - b.x, a.y - b.y, a.z - b.z};
}

inline double dot(const Point3d& a, const Point3d& b) {
  return a.x * b.x + a.y * b.y + a.z * b.z;
}

inline double dist2(const Point3d& a, const Point3d& b) {
  const double dx = a.x - b.x;
  const double dy = a.y - b.y;
  const double dz = a.z - b.z;
  return dx * dx + dy * dy + dz * dz;
}

inline Point3d cross(const Point3d& a, const Point3d& b) {
  return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}

inline void orient_normal(Point3d* n) {
  if (std::abs(n->z) > 1e-12) {
    if (n->z < 0.0) {
      n->x = -n->x;
      n->y = -n->y;
      n->z = -n->z;
    }
  } else if (std::abs(n->y) > 1e-12) {
    if (n->y < 0.0) {
      n->x = -n->x;
      n->y = -n->y;
      n->z = -n->z;
    }
  } else if (n->x < 0.0) {
    n->x = -n->x;
    n->y = -n->y;
    n->z = -n->z;
  }
}

inline bool normalize(Point3d* n) {
  const double len = length3(*n);
  if (!(len > 0.0) || !std::isfinite(len)) return false;
  n->x /= len;
  n->y /= len;
  n->z /= len;
  return true;
}

inline std::pmr::vector<std::size_t> collect_valid_indices(const ObjectModel3DData& model) {
  std::pmr::vector<std::size_t> ids{runtime::scratch_resource()};
  ids.reserve(model.points.size());
  for (std::size_t i = 0; i < model.points.size(); ++i) {
    if (point_valid(model, i)) ids.push_back(i);
  }
  return ids;
}

inline double huber_weight(double residual, double scale) {
  const double abs_r = std::abs(residual);
  if (!(scale > 0.0) || abs_r <= scale) return 1.0;
  return scale / abs_r;
}

struct Lcg {
  std::uint64_t state;

  explicit Lcg(std::uint64_t seed) : state(seed == 0 ? 1 : seed) {}

  std::uint64_t next() {
    state = state * 6364136223846793005ULL + 1ULL;
    return state;
  }

  std::size_t index(std::size_t n) { return static_cast<std::size_t>(next() >> 33) % n; }
};

inline void require_matching_gen_params(const core::Tuple& names, const core::Tuple& values,
                                        const char* op) {
  if (names.size() != values.size()) {
    fail(core::Status::InvalidArgument, op, "generic parameter tuple sizes must match");
  }
}

inline bool parse_boolean_gen(const core::Value& value, const char* op, const char* parameter) {
  if (value.kind() != core::ValueKind::String) {
    fail_value(op, parameter, "boolean generic parameters must be 'true' or 'false'");
  }
  const std::string text(value.as_string().view());
  if (text == "true") return true;
  if (text == "false") return false;
  fail_value(op, parameter, "boolean generic parameters must be 'true' or 'false'");
  return false;
}

inline double parse_real_gen(const core::Value& value, const char* op, const char* parameter) {
  try {
    const double number = value.as_real64();
    if (!std::isfinite(number)) fail_value(op, parameter, "value must be finite");
    return number;
  } catch (const core::Exception& error) {
    if (error.status() == core::Status::TypeMismatch) {
      fail_value(op, parameter, "value must be numeric");
    }
    throw;
  }
}

inline std::int64_t parse_int_gen(const core::Value& value, const char* op, const char* parameter) {
  try {
    return value.as_int64();
  } catch (const core::Exception& error) {
    if (error.status() == core::Status::TypeMismatch) {
      fail_value(op, parameter, "value must be an integer");
    }
    throw;
  }
}

inline void mark_seen(bool* seen, const char* op, const char* parameter) {
  if (*seen) fail_value(op, parameter, "generic parameter specified more than once");
  *seen = true;
}

void jacobi_eigen3(double a[3][3], double eval[3], double vec[3][3]);
bool pca_normal_raw(const Point3d* pts, const double* weights, std::size_t count, Point3d* normal);
bool pca_normal(const Point3d* pts, std::size_t count, Point3d* normal);

}  // namespace mv::reconstruction::ops_detail
