#include <calibration/targets/calplate.hpp>
#include <calibration/targets/calplate_internal.hpp>
#include <calibration/camera_calib/homography.hpp>
#include <calibration/camera_calib/initialize.hpp>
#include <calibration/camera_model.hpp>
#include <calibration/camera_parameters.hpp>
#include <calibration/geometry3d.hpp>
#include <calibration/model.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <utility>
#include <vector>

#include <core/exception.hpp>

namespace mv::calibration::calplate_detail {

bool solve3(double A[3][3], const double b[3], double x[3]) {
  double m[3][4] = {
      {A[0][0], A[0][1], A[0][2], b[0]},
      {A[1][0], A[1][1], A[1][2], b[1]},
      {A[2][0], A[2][1], A[2][2], b[2]},
  };
  for (int col = 0; col < 3; ++col) {
    int pivot = col;
    for (int row = col + 1; row < 3; ++row) {
      if (std::abs(m[row][col]) > std::abs(m[pivot][col])) pivot = row;
    }
    if (!(std::abs(m[pivot][col]) > 1e-18)) return false;
    if (pivot != col) {
      for (int k = col; k < 4; ++k)
        std::swap(m[col][k], m[pivot][k]);
    }
    const double inv = 1.0 / m[col][col];
    for (int k = col; k < 4; ++k)
      m[col][k] *= inv;
    for (int row = 0; row < 3; ++row) {
      if (row == col) continue;
      const double f = m[row][col];
      for (int k = col; k < 4; ++k)
        m[row][k] -= f * m[col][k];
    }
  }
  x[0] = m[0][3];
  x[1] = m[1][3];
  x[2] = m[2][3];
  return std::isfinite(x[0]) && std::isfinite(x[1]) && std::isfinite(x[2]);
}

bool solve5(double A[5][5], const double b[5], double x[5]) {
  double m[5][6];
  for (int i = 0; i < 5; ++i) {
    for (int j = 0; j < 5; ++j)
      m[i][j] = A[i][j];
    m[i][5] = b[i];
  }
  for (int col = 0; col < 5; ++col) {
    int pivot = col;
    for (int row = col + 1; row < 5; ++row) {
      if (std::abs(m[row][col]) > std::abs(m[pivot][col])) pivot = row;
    }
    if (!(std::abs(m[pivot][col]) > 1e-18)) return false;
    if (pivot != col) {
      for (int k = col; k < 6; ++k)
        std::swap(m[col][k], m[pivot][k]);
    }
    const double inv = 1.0 / m[col][col];
    for (int k = col; k < 6; ++k)
      m[col][k] *= inv;
    for (int row = 0; row < 5; ++row) {
      if (row == col) continue;
      const double f = m[row][col];
      for (int k = col; k < 6; ++k)
        m[row][k] -= f * m[col][k];
    }
  }
  for (int i = 0; i < 5; ++i)
    x[i] = m[i][5];
  return std::isfinite(x[0]);
}

int otsu_threshold(const std::uint8_t* pixels, std::size_t width, std::size_t height,
                   std::size_t stride) {
  std::array<int, 256> hist{};
  int total = 0;
  for (std::size_t r = 0; r < height; ++r) {
    const auto* row = pixels + r * stride;
    for (std::size_t c = 0; c < width; ++c) {
      hist[row[c]] += 1;
      ++total;
    }
  }
  if (total <= 0) return 128;
  double sum = 0.0;
  for (int i = 0; i < 256; ++i)
    sum += static_cast<double>(i) * static_cast<double>(hist[i]);
  double sum_b = 0.0;
  int w_b = 0;
  double best_var = -1.0;
  int best_t = 128;
  for (int t = 0; t < 256; ++t) {
    w_b += hist[t];
    if (w_b == 0) continue;
    const int w_f = total - w_b;
    if (w_f == 0) break;
    sum_b += static_cast<double>(t) * static_cast<double>(hist[t]);
    const double m_b = sum_b / static_cast<double>(w_b);
    const double m_f = (sum - sum_b) / static_cast<double>(w_f);
    const double diff = m_b - m_f;
    const double var = static_cast<double>(w_b) * static_cast<double>(w_f) * diff * diff;
    if (var > best_var) {
      best_var = var;
      best_t = t;
    }
  }
  return best_t;
}

namespace {

struct Rc {
  int r{};
  int c{};
};

bool fit_taubin_center(const std::vector<Vec2>& pts, double& col, double& row) {
  const std::size_t n = pts.size();
  if (n < 4) return false;
  double mean_x = 0.0;
  double mean_y = 0.0;
  for (const auto& p : pts) {
    mean_x += p.x;
    mean_y += p.y;
  }
  const double inv = 1.0 / static_cast<double>(n);
  mean_x *= inv;
  mean_y *= inv;
  if (n < 8) {
    col = mean_x;
    row = mean_y;
    return true;
  }

  double Mxx = 0.0;
  double Myy = 0.0;
  double Mxy = 0.0;
  double Mxz = 0.0;
  double Myz = 0.0;
  double Mzz = 0.0;
  for (const auto& p : pts) {
    const double Xi = p.x - mean_x;
    const double Yi = p.y - mean_y;
    const double Zi = Xi * Xi + Yi * Yi;
    Mxy += Xi * Yi;
    Mxx += Xi * Xi;
    Myy += Yi * Yi;
    Mxz += Xi * Zi;
    Myz += Yi * Zi;
    Mzz += Zi * Zi;
  }
  Mxx *= inv;
  Myy *= inv;
  Mxy *= inv;
  Mxz *= inv;
  Myz *= inv;
  Mzz *= inv;

  const double Mz = Mxx + Myy;
  const double Cov_xy = Mxx * Myy - Mxy * Mxy;
  const double Var_z = Mzz - Mz * Mz;
  const double A3 = 4.0 * Mz;
  const double A2 = -3.0 * Mz * Mz - Mzz;
  const double A1 = Var_z * Mz + 4.0 * Cov_xy * Mz - Mxz * Mxz - Myz * Myz;
  const double A0 = Mxz * (Mxz * Myy - Myz * Mxy) + Myz * (Myz * Mxx - Mxz * Mxy) - Var_z * Cov_xy;
  const double A22 = A2 + A2;
  const double A33 = A3 + A3 + A3;

  double x = 0.0;
  for (int i = 0; i < 24; ++i) {
    const double y = A0 + x * (A1 + x * (A2 + x * A3));
    const double Dy = A1 + x * (A22 + x * A33);
    if (!(std::abs(Dy) > 1e-18)) break;
    const double xnew = x - y / Dy;
    if (std::abs(xnew - x) <= 1e-12 * std::max(1.0, std::abs(xnew))) {
      x = xnew;
      break;
    }
    x = xnew;
  }

  const double det = x * x - x * Mz + Cov_xy;
  if (!(std::abs(det) > 1e-14)) {
    col = mean_x;
    row = mean_y;
    return true;
  }
  col = mean_x + 0.5 * (Mxz * (Myy - x) - Myz * Mxy) / det;
  row = mean_y + 0.5 * (Myz * (Mxx - x) - Mxz * Mxy) / det;
  if (!std::isfinite(col) || !std::isfinite(row)) {
    col = mean_x;
    row = mean_y;
  }
  return true;
}

bool fit_ellipse_center(const std::vector<Vec2>& pts, double& col, double& row) {
  const std::size_t n = pts.size();
  if (n < 8) return false;
  double mean_x = 0.0;
  double mean_y = 0.0;
  for (const auto& p : pts) {
    mean_x += p.x;
    mean_y += p.y;
  }
  const double inv = 1.0 / static_cast<double>(n);
  mean_x *= inv;
  mean_y *= inv;
  double AtA[5][5]{};
  double Atb[5]{};
  for (const auto& p : pts) {
    const double x = p.x - mean_x;
    const double y = p.y - mean_y;
    const double d[5] = {x * x, x * y, y * y, x, y};
    for (int i = 0; i < 5; ++i) {
      Atb[i] += d[i];
      for (int j = 0; j < 5; ++j)
        AtA[i][j] += d[i] * d[j];
    }
  }
  double coef[5]{};
  if (!solve5(AtA, Atb, coef)) return false;
  const double a = coef[0];
  const double b = coef[1];
  const double c = coef[2];
  const double d = coef[3];
  const double e = coef[4];
  const double den = b * b - 4.0 * a * c;
  if (!(den < -1e-14)) return false;
  col = mean_x + (2.0 * c * d - b * e) / den;
  row = mean_y + (2.0 * a * e - b * d) / den;
  if (!std::isfinite(col) || !std::isfinite(row)) return false;
  if (std::hypot(col - mean_x, row - mean_y) > 6.0) return false;
  return true;
}

template <typename ValueAt>
bool center_from_outer_iso(const std::vector<Rc>& members, ValueAt value_at, double iso,
                           double& out_row, double& out_col) {
  if (members.size() < 4) return false;
  int rmin = members[0].r;
  int rmax = members[0].r;
  int cmin = members[0].c;
  int cmax = members[0].c;
  for (const auto& p : members) {
    rmin = std::min(rmin, p.r);
    rmax = std::max(rmax, p.r);
    cmin = std::min(cmin, p.c);
    cmax = std::max(cmax, p.c);
  }
  const int r0 = rmin - 1;
  const int c0 = cmin - 1;
  const int bh = rmax - rmin + 3;
  const int bw = cmax - cmin + 3;
  if (bh < 3 || bw < 3) return false;
  std::vector<std::uint8_t> mask(static_cast<std::size_t>(bh) * static_cast<std::size_t>(bw), 0);
  auto at = [&](int r, int c) -> std::uint8_t& {
    return mask[static_cast<std::size_t>(r - r0) * static_cast<std::size_t>(bw) +
                static_cast<std::size_t>(c - c0)];
  };
  for (const auto& p : members)
    at(p.r, p.c) = 1;

  std::deque<Rc> q;
  for (int r = r0; r < r0 + bh; ++r) {
    for (int c = c0; c < c0 + bw; ++c) {
      if (r != r0 && r != r0 + bh - 1 && c != c0 && c != c0 + bw - 1) continue;
      if (at(r, c) != 0) continue;
      at(r, c) = 2;
      q.push_back({r, c});
    }
  }
  constexpr int kDr[4] = {-1, 1, 0, 0};
  constexpr int kDc[4] = {0, 0, -1, 1};
  while (!q.empty()) {
    const Rc p = q.front();
    q.pop_front();
    for (int k = 0; k < 4; ++k) {
      const int nr = p.r + kDr[k];
      const int nc = p.c + kDc[k];
      if (nr < r0 || nc < c0 || nr >= r0 + bh || nc >= c0 + bw) continue;
      if (at(nr, nc) != 0) continue;
      at(nr, nc) = 2;
      q.push_back({nr, nc});
    }
  }

  std::vector<Vec2> contour;
  contour.reserve(members.size() * 2);
  double sum_r = 0.0;
  double sum_c = 0.0;
  int n_outer = 0;
  for (const auto& p : members) {
    bool outer = false;
    for (int k = 0; k < 4; ++k) {
      const int nr = p.r + kDr[k];
      const int nc = p.c + kDc[k];
      const bool ext = (nr < r0 || nc < c0 || nr >= r0 + bh || nc >= c0 + bw) || at(nr, nc) == 2;
      if (!ext) continue;
      outer = true;
      const double v = value_at(p.r, p.c);
      const double vn = value_at(nr, nc);
      const double dv = v - vn;
      double t = 0.0;
      if (std::abs(dv) > 1e-9) t = (v - iso) / dv;
      if (!std::isfinite(t)) t = 0.0;
      t = std::clamp(t, 0.0, 1.0);
      contour.push_back({static_cast<double>(p.c) + t * static_cast<double>(nc - p.c),
                         static_cast<double>(p.r) + t * static_cast<double>(nr - p.r)});
    }
    if (outer) {
      sum_r += static_cast<double>(p.r);
      sum_c += static_cast<double>(p.c);
      ++n_outer;
    }
  }

  double col = 0.0;
  double row = 0.0;
  if (fit_ellipse_center(contour, col, row) || fit_taubin_center(contour, col, row)) {
    out_row = row;
    out_col = col;
    return true;
  }
  if (n_outer < 4) return false;
  out_row = sum_r / static_cast<double>(n_outer);
  out_col = sum_c / static_cast<double>(n_outer);
  return std::isfinite(out_row) && std::isfinite(out_col);
}

}  // namespace

bool gray_centroid(const std::uint8_t* pixels, int width, int height, int stride, bool light,
                   double row, double col, double radius, double& out_row, double& out_col) {
  if (!(radius >= 1.2) || pixels == nullptr) return false;
  double cr = row;
  double cc = col;
  bool ok = false;
  for (int iter = 0; iter < 2; ++iter) {
    const int rad = std::max(2, static_cast<int>(std::ceil(1.70 * radius)));
    const int r0 = static_cast<int>(std::lround(cr));
    const int c0 = static_cast<int>(std::lround(cc));
    double ata[3][3]{};
    double atb[3]{};
    int n_bg = 0;
    double peak = light ? 0.0 : 255.0;
    const double r_out = 1.70 * radius;
    const double r_bg0 = 1.22 * radius;
    const double r_in = 1.12 * radius;
    const double r_out2 = r_out * r_out;
    const double r_bg02 = r_bg0 * r_bg0;
    const double r_in2 = r_in * r_in;
    for (int dr = -rad; dr <= rad; ++dr) {
      for (int dc = -rad; dc <= rad; ++dc) {
        const double d2 = static_cast<double>(dr * dr + dc * dc);
        if (d2 > r_out2) continue;
        const int rr = r0 + dr;
        const int cc_i = c0 + dc;
        if (rr < 0 || cc_i < 0 || rr >= height || cc_i >= width) continue;
        const double value = static_cast<double>(pixels[rr * stride + cc_i]);
        if (light)
          peak = std::max(peak, value);
        else
          peak = std::min(peak, value);
        if (d2 < r_bg02) continue;
        const double p[3] = {static_cast<double>(dr), static_cast<double>(dc), 1.0};
        for (int i = 0; i < 3; ++i) {
          atb[i] += p[i] * value;
          for (int j = 0; j < 3; ++j)
            ata[i][j] += p[i] * p[j];
        }
        ++n_bg;
      }
    }
    double plane[3] = {0.0, 0.0, light ? peak : peak};
    if (n_bg >= 8) {
      double x[3]{};
      if (solve3(ata, atb, x)) {
        plane[0] = x[0];
        plane[1] = x[1];
        plane[2] = x[2];
      }
    }
    double best_res = 0.0;
    for (int dr = -rad; dr <= rad; ++dr) {
      for (int dc = -rad; dc <= rad; ++dc) {
        const double d2 = static_cast<double>(dr * dr + dc * dc);
        if (d2 > r_in2) continue;
        const int rr = r0 + dr;
        const int cc_i = c0 + dc;
        if (rr < 0 || cc_i < 0 || rr >= height || cc_i >= width) continue;
        const double value = static_cast<double>(pixels[rr * stride + cc_i]);
        const double bg =
            plane[0] * static_cast<double>(dr) + plane[1] * static_cast<double>(dc) + plane[2];
        const double res = light ? (value - bg) : (bg - value);
        if (res > best_res) best_res = res;
      }
    }
    if (!(best_res > 4.0)) continue;
    const double t = 0.28 * best_res;
    const double iso = 0.5 * (best_res + t);
    std::vector<Rc> members;
    members.reserve(64);
    auto residual_at = [&](int rr, int cc_i) -> double {
      if (rr < 0 || cc_i < 0 || rr >= height || cc_i >= width) return 0.0;
      const double value = static_cast<double>(pixels[rr * stride + cc_i]);
      const double bg = plane[0] * static_cast<double>(rr - r0) +
                        plane[1] * static_cast<double>(cc_i - c0) + plane[2];
      return light ? (value - bg) : (bg - value);
    };
    for (int dr = -rad; dr <= rad; ++dr) {
      for (int dc = -rad; dc <= rad; ++dc) {
        const double d2 = static_cast<double>(dr * dr + dc * dc);
        if (d2 > r_in2) continue;
        const int rr = r0 + dr;
        const int cc_i = c0 + dc;
        if (rr < 0 || cc_i < 0 || rr >= height || cc_i >= width) continue;
        if (residual_at(rr, cc_i) <= t) continue;
        members.push_back({rr, cc_i});
      }
    }
    if (members.size() < 4) continue;
    double nr = cr;
    double nc = cc;
    if (!center_from_outer_iso(members, residual_at, iso, nr, nc)) {
      double sum_w = 0.0;
      double sum_wr = 0.0;
      double sum_wc = 0.0;
      for (const auto& p : members) {
        sum_w += 1.0;
        sum_wr += static_cast<double>(p.r);
        sum_wc += static_cast<double>(p.c);
      }
      nr = sum_wr / sum_w;
      nc = sum_wc / sum_w;
    }
    cr = nr;
    cc = nc;
    ok = true;
  }
  if (!ok) return false;
  out_row = cr;
  out_col = cc;
  return true;
}

std::vector<Blob> extract_blobs(const std::uint8_t* pixels, std::size_t width, std::size_t height,
                                std::size_t stride, bool light, double threshold,
                                std::size_t min_area, std::size_t max_area) {
  threshold = std::clamp(threshold, 1.0, 254.0);
  const auto is_foreground = [light, threshold](std::uint8_t value) {
    const double v = static_cast<double>(value);
    return light ? v > threshold : v < threshold;
  };
  const auto weight_of = [light, threshold](std::uint8_t value) {
    const double v = static_cast<double>(value);
    return light ? v - threshold : threshold - v;
  };

  std::vector<std::uint8_t> seen(width * height, 0);
  std::vector<Blob> blobs;
  constexpr int kDrs[4] = {-1, 1, 0, 0};
  constexpr int kDcs[4] = {0, 0, -1, 1};
  const int height_i = static_cast<int>(height);
  const int width_i = static_cast<int>(width);

  for (std::size_t r = 0; r < height; ++r) {
    for (std::size_t c = 0; c < width; ++c) {
      const std::size_t idx = r * width + c;
      if (seen[idx] || !is_foreground(pixels[r * stride + c])) continue;

      std::deque<std::pair<int, int>> queue;
      queue.emplace_back(static_cast<int>(r), static_cast<int>(c));
      seen[idx] = 1;

      double sum_w = 0.0;
      double sum_wr = 0.0;
      double sum_wc = 0.0;
      double sum_v = 0.0;
      double blob_peak = light ? 0.0 : 255.0;
      std::size_t area = 0;
      bool clipped = false;
      std::vector<Rc> members;
      members.reserve(64);
      while (!queue.empty()) {
        const auto [rr, cc] = queue.front();
        queue.pop_front();
        if (rr == 0 || cc == 0 || rr == height_i - 1 || cc == width_i - 1) clipped = true;
        const auto value =
            pixels[static_cast<std::size_t>(rr) * stride + static_cast<std::size_t>(cc)];
        const double weight = weight_of(value);
        const double v = static_cast<double>(value);
        sum_w += weight;
        sum_wr += weight * static_cast<double>(rr);
        sum_wc += weight * static_cast<double>(cc);
        sum_v += v;
        if (light)
          blob_peak = std::max(blob_peak, v);
        else
          blob_peak = std::min(blob_peak, v);
        members.push_back({rr, cc});
        ++area;

        for (int k = 0; k < 4; ++k) {
          const int nr = rr + kDrs[k];
          const int nc = cc + kDcs[k];
          if (nr < 0 || nc < 0 || nr >= height_i || nc >= width_i) continue;
          const std::size_t neighbor =
              static_cast<std::size_t>(nr) * width + static_cast<std::size_t>(nc);
          if (seen[neighbor]) continue;
          if (!is_foreground(
                  pixels[static_cast<std::size_t>(nr) * stride + static_cast<std::size_t>(nc)])) {
            continue;
          }
          seen[neighbor] = 1;
          queue.emplace_back(nr, nc);
        }
      }

      if (area < min_area || area > max_area || !(sum_w > 0.0)) continue;
      const double hole_cut = light ? threshold + 0.25 * (blob_peak - threshold)
                                    : threshold - 0.25 * (threshold - blob_peak);
      double clip_w = 0.0;
      double clip_wr = 0.0;
      double clip_wc = 0.0;
      for (const auto& p : members) {
        const double v = static_cast<double>(
            pixels[static_cast<std::size_t>(p.r) * stride + static_cast<std::size_t>(p.c)]);
        if (light && v < hole_cut) continue;
        if (!light && v > hole_cut) continue;
        const double w = light ? v - threshold : threshold - v;
        if (w <= 0.0) continue;
        clip_w += w;
        clip_wr += w * static_cast<double>(p.r);
        clip_wc += w * static_cast<double>(p.c);
      }
      Blob blob;
      blob.row = clip_w > 0.0 ? clip_wr / clip_w : sum_wr / sum_w;
      blob.col = clip_w > 0.0 ? clip_wc / clip_w : sum_wc / sum_w;
      auto gray_at = [&](int rr, int cc) -> double {
        if (rr < 0 || cc < 0 || rr >= height_i || cc >= width_i) return light ? 0.0 : 255.0;
        return static_cast<double>(
            pixels[static_cast<std::size_t>(rr) * stride + static_cast<std::size_t>(cc)]);
      };
      const double iso = 0.5 * (blob_peak + threshold);
      double er = blob.row;
      double ec = blob.col;
      if (center_from_outer_iso(members, gray_at, iso, er, ec)) {
        blob.row = er;
        blob.col = ec;
      }
      const double mean_v = sum_v / static_cast<double>(area);
      const double radius =
          std::max(1.0, std::sqrt(static_cast<double>(area) / 3.14159265358979323846));
      const int rad = std::max(1, static_cast<int>(std::lround(0.35 * radius)));
      double inner_sum = 0.0;
      int inner_n = 0;
      const int ir0 = static_cast<int>(std::lround(blob.row));
      const int ic0 = static_cast<int>(std::lround(blob.col));
      for (int dr = -rad; dr <= rad; ++dr) {
        for (int dc = -rad; dc <= rad; ++dc) {
          if (dr * dr + dc * dc > rad * rad) continue;
          const int rr = ir0 + dr;
          const int cc = ic0 + dc;
          if (rr < 0 || cc < 0 || rr >= height_i || cc >= width_i) continue;
          inner_sum += static_cast<double>(
              pixels[static_cast<std::size_t>(rr) * stride + static_cast<std::size_t>(cc)]);
          ++inner_n;
        }
      }
      const double inner_mean = inner_n > 0 ? inner_sum / static_cast<double>(inner_n) : mean_v;
      blob.hole_score = light ? (mean_v - inner_mean) : (inner_mean - mean_v);
      blob.hole = blob.hole_score > kHoleScoreMark;
      blob.clipped = clipped;
      blobs.push_back(blob);
    }
  }

  return blobs;
}

}  // namespace mv::calibration::calplate_detail

namespace mv::calibration {
namespace {

using namespace calplate_detail;

double median_nearest_spacing(const std::vector<double>& rows, const std::vector<double>& columns) {
  const std::size_t n = rows.size();
  if (n < 2) return 0.0;
  std::vector<double> nns;
  nns.reserve(n);
  for (std::size_t i = 0; i < n; ++i) {
    double best = std::numeric_limits<double>::infinity();
    for (std::size_t j = 0; j < n; ++j) {
      if (i == j) continue;
      best = std::min(best, std::hypot(rows[i] - rows[j], columns[i] - columns[j]));
    }
    if (std::isfinite(best)) nns.push_back(best);
  }
  if (nns.empty()) return 0.0;
  const std::size_t mid = nns.size() / 2;
  std::nth_element(nns.begin(), nns.begin() + static_cast<std::ptrdiff_t>(mid), nns.end());
  if (nns.size() % 2 == 1) return nns[mid];
  const double upper = nns[mid];
  std::nth_element(nns.begin(), nns.begin() + static_cast<std::ptrdiff_t>(mid - 1), nns.end());
  return 0.5 * (upper + nns[mid - 1]);
}

bool project_camera_ok(const CameraParameters& cam, const Point3d& cam_pt, Point2d& out) {
  if (is_perspective(cam) && !(cam_pt.z > 1e-12)) return false;
  try {
    out = project_camera_point(cam, cam_pt);
  } catch (const core::Exception&) {
    return false;
  }
  return std::isfinite(out.row) && std::isfinite(out.col);
}

bool project_plate_point(const CameraParameters& cam, const Pose3d& pose, const Point3d& plate,
                         Point2d& out) {
  return project_camera_ok(cam, transform_point(pose, plate), out);
}

bool fit_ellipse_center(const std::vector<Point2d>& pts, Point2d& center,
                        double max_from_mean = 6.0) {
  const std::size_t n = pts.size();
  if (n < 8) return false;
  double mean_c = 0.0;
  double mean_r = 0.0;
  for (const auto& p : pts) {
    mean_c += p.col;
    mean_r += p.row;
  }
  const double inv = 1.0 / static_cast<double>(n);
  mean_c *= inv;
  mean_r *= inv;
  double AtA[5][5]{};
  double Atb[5]{};
  for (const auto& p : pts) {
    const double x = p.col - mean_c;
    const double y = p.row - mean_r;
    const double d[5] = {x * x, x * y, y * y, x, y};
    for (int i = 0; i < 5; ++i) {
      Atb[i] += d[i];
      for (int j = 0; j < 5; ++j)
        AtA[i][j] += d[i] * d[j];
    }
  }
  double coef[5]{};
  if (!solve5(AtA, Atb, coef)) return false;
  const double a = coef[0];
  const double b = coef[1];
  const double c = coef[2];
  const double d = coef[3];
  const double e = coef[4];
  const double den = b * b - 4.0 * a * c;
  if (!(den < -1e-14)) return false;
  center.col = mean_c + (2.0 * c * d - b * e) / den;
  center.row = mean_r + (2.0 * a * e - b * d) / den;
  if (!std::isfinite(center.row) || !std::isfinite(center.col)) return false;
  if (std::hypot(center.col - mean_c, center.row - mean_r) > max_from_mean) return false;
  return true;
}

bool bilinear_gray8(const std::uint8_t* pixels, int width, int height, int stride, double row,
                    double col, double& value) {
  if (pixels == nullptr) return false;
  if (!(row >= 0.0 && col >= 0.0 && row < static_cast<double>(height - 1) &&
        col < static_cast<double>(width - 1))) {
    return false;
  }
  const int r0 = static_cast<int>(row);
  const int c0 = static_cast<int>(col);
  const int r1 = r0 + 1;
  const int c1 = c0 + 1;
  const double fr = row - static_cast<double>(r0);
  const double fc = col - static_cast<double>(c0);
  const double i00 = static_cast<double>(pixels[r0 * stride + c0]);
  const double i01 = static_cast<double>(pixels[r0 * stride + c1]);
  const double i10 = static_cast<double>(pixels[r1 * stride + c0]);
  const double i11 = static_cast<double>(pixels[r1 * stride + c1]);
  value = (1.0 - fr) * ((1.0 - fc) * i00 + fc * i01) + fr * ((1.0 - fc) * i10 + fc * i11);
  return true;
}

bool sample_outer_edge_on_ray(const std::uint8_t* pixels, int width, int height, int stride,
                              bool light_on_dark, double seed_row, double seed_col, double dr,
                              double dc, double t_lo, double t_hi, Point2d& edge) {
  constexpr double kDt = 0.25;
  constexpr double kMinGrad = 12.0;
  constexpr int kMaxSamples = 256;
  double samples[kMaxSamples];
  int n = 0;
  for (double t = t_lo; t <= t_hi + 1e-12; t += kDt) {
    if (n >= kMaxSamples) break;
    double v = 0.0;
    if (!bilinear_gray8(pixels, width, height, stride, seed_row + t * dr, seed_col + t * dc, v)) {
      break;
    }
    samples[n++] = v;
  }
  if (n < 4) return false;
  const int n_d = n - 1;
  auto score_at = [&](int i) -> double {
    const double d_i = (samples[i + 1] - samples[i]) / kDt;
    return light_on_dark ? -d_i : d_i;
  };
  // 外缘取最外侧强局部峰，而非全局 |dI| 最大值；孔洞及内部阴影沿射线也呈亮→暗。
  int best = -1;
  for (int i = n_d - 2; i >= 1; --i) {
    const double score = score_at(i);
    if (!(score >= kMinGrad)) continue;
    if (score >= score_at(i - 1) && score >= score_at(i + 1)) {
      best = i;
      break;
    }
  }
  if (best < 1 || best > n_d - 2) return false;

  const double ym1 = (samples[best] - samples[best - 1]) / kDt;
  const double y0 = (samples[best + 1] - samples[best]) / kDt;
  const double yp1 = (samples[best + 2] - samples[best + 1]) / kDt;
  const double denom = ym1 - 2.0 * y0 + yp1;
  double offset = 0.0;
  if (std::abs(denom) > 1e-12) offset = 0.5 * (ym1 - yp1) / denom;
  offset = std::clamp(offset, -0.75, 0.75);
  const double t_edge = t_lo + (static_cast<double>(best) + 0.5 + offset) * kDt;
  if (!(t_edge >= t_lo && t_edge <= t_hi)) return false;
  edge.row = seed_row + t_edge * dr;
  edge.col = seed_col + t_edge * dc;
  return std::isfinite(edge.row) && std::isfinite(edge.col);
}

bool refine_mark_outer_edge_ellipse(const std::uint8_t* pixels, int width, int height, int stride,
                                    bool light_on_dark, double seed_row, double seed_col,
                                    double r_px, double& out_row, double& out_col,
                                    std::size_t min_pts = kOuterEdgeMinRays, double max_shift = 1.5,
                                    double max_from_mean = 6.0) {
  if (!(r_px >= 1.5)) return false;
  const double t_lo = kOuterEdgeRayLo * r_px;
  const double t_hi = kOuterEdgeRayHi * r_px;
  if (!(t_hi > t_lo + 0.5)) return false;
  std::vector<Point2d> edges;
  edges.reserve(static_cast<std::size_t>(kOuterEdgeRays));
  for (int k = 0; k < kOuterEdgeRays; ++k) {
    const double a = 2.0 * kPi * static_cast<double>(k) / static_cast<double>(kOuterEdgeRays);
    Point2d edge;
    if (!sample_outer_edge_on_ray(pixels, width, height, stride, light_on_dark, seed_row, seed_col,
                                  std::sin(a), std::cos(a), t_lo, t_hi, edge)) {
      continue;
    }
    edges.push_back(edge);
  }
  if (edges.size() < min_pts) return false;
  Point2d center;
  if (!fit_ellipse_center(edges, center, max_from_mean)) return false;
  if (std::hypot(center.row - seed_row, center.col - seed_col) > max_shift) return false;
  out_row = center.row;
  out_col = center.col;
  return true;
}

double projected_mark_radius_px(const CameraParameters& cam, const Pose3d& pose,
                                const Point3d& plate, double radius) {
  if (!(radius > 0.0)) return 0.0;
  Point2d p0;
  Point2d p1;
  if (!project_plate_point(cam, pose, plate, p0)) return 0.0;
  if (!project_plate_point(cam, pose, {plate.x + radius, plate.y, plate.z}, p1)) return 0.0;
  const double r_px = std::hypot(p1.row - p0.row, p1.col - p0.col);
  return std::isfinite(r_px) ? r_px : 0.0;
}

bool center_inside_image(double row, double col, int width, int height, double inset) {
  return row >= inset && col >= inset && row < static_cast<double>(height) - inset &&
         col < static_cast<double>(width) - inset;
}

int observed_hex_neighbors(std::size_t index, std::int64_t rows, std::int64_t columns,
                           const std::vector<std::uint8_t>& have) {
  if (columns < 1 || rows < 1) return 0;
  const int r = static_cast<int>(index / static_cast<std::size_t>(columns));
  const int c = static_cast<int>(index % static_cast<std::size_t>(columns));
  int n = 0;
  for (int dir = 0; dir < 6; ++dir) {
    int nr = 0;
    int nc = 0;
    hex_neighbor_rc(r, c, dir, nr, nc);
    if (nr < 0 || nc < 0 || nr >= rows || nc >= columns) continue;
    const auto id = static_cast<std::size_t>(nr) * static_cast<std::size_t>(columns) +
                    static_cast<std::size_t>(nc);
    if (id < have.size() && have[id] != 0) ++n;
  }
  return n;
}

void fill_predicted_calplate_marks(const std::uint8_t* pixels, int width, int height, int stride,
                                   const CameraParameters& cam, const CalplateDescription& descr,
                                   CalibrationObservation& obs) {
  if (!obs.initial_pose.has_value() || pixels == nullptr) return;
  if (descr.rows < 1 || descr.columns < 1) return;
  const Pose3d& pose = *obs.initial_pose;
  std::vector<std::uint8_t> have(descr.points.size(), 0);
  for (const auto idx : obs.indices) {
    if (idx >= 0 && static_cast<std::size_t>(idx) < have.size())
      have[static_cast<std::size_t>(idx)] = 1;
  }
  const double spacing = median_nearest_spacing(obs.rows, obs.columns);
  const double min_sep = 0.35 * spacing;
  const double r_fallback = 0.5 * spacing;

  // 仅从实测晶格扩展；孤立投影边缘行有两个邻居，裁剪后的板角至少三侧相连。
  for (int pass = 0; pass < 8; ++pass) {
    bool added = false;
    for (std::size_t i = 0; i < descr.points.size(); ++i) {
      if (have[i] != 0) continue;
      if (observed_hex_neighbors(i, descr.rows, descr.columns, have) < 3) continue;
      Point2d proj;
      if (!project_plate_point(cam, pose, descr.points[i], proj)) continue;
      // HALCON 只要求标记中心在图像内，即使圆盘被裁剪；内缩约 2 px 保证种子周围双线性采样有效。
      if (!center_inside_image(proj.row, proj.col, width, height, kFillCenterInsetPx)) continue;

      bool too_close = false;
      for (std::size_t k = 0; k < obs.rows.size(); ++k) {
        if (std::hypot(proj.row - obs.rows[k], proj.col - obs.columns[k]) < min_sep) {
          too_close = true;
          break;
        }
      }
      if (too_close) continue;

      double r_px = r_fallback;
      if (i < descr.radii.size()) {
        const double rp = projected_mark_radius_px(cam, pose, descr.points[i], descr.radii[i]);
        if (rp > 1.2) r_px = rp;
      }
      if (!(r_px >= 1.5)) continue;
      r_px = std::min(r_px, 64.0);

      double nr = proj.row;
      double nc = proj.col;
      if (!refine_mark_outer_edge_ellipse(pixels, width, height, stride, descr.light_on_dark,
                                          proj.row, proj.col, r_px, nr, nc, kFillMinRays, 2.0,
                                          32.0)) {
        continue;
      }
      // 裁剪圆盘的种子可在图内约 2 px；贴框拟合中心对应 HALCON 省略的标记。
      // 用 min(width,height) 的约 1.5% 匹配该集合，不使用 10.5 px 匹配边距。
      const double accept_inset =
          std::max(kFillCenterInsetPx,
                   kFillAcceptInsetFrac * static_cast<double>((std::min)(width, height)));
      if (!center_inside_image(nr, nc, width, height, accept_inset)) continue;

      obs.rows.push_back(nr);
      obs.columns.push_back(nc);
      obs.indices.push_back(static_cast<std::int64_t>(i));
      have[i] = 1;
      added = true;
    }
    if (!added) break;
  }
}

void estimate_calplate_pose(const CameraParameters& cam, const std::vector<Point3d>& points,
                            CalibrationObservation& obs) {
  if (is_perspective(cam)) {
    obs.initial_pose =
        estimate_planar_pose_perspective(cam, points, obs.rows, obs.columns, obs.indices);
  } else {
    obs.initial_pose =
        estimate_planar_pose_telecentric(cam, points, obs.rows, obs.columns, obs.indices);
  }
}

}  // namespace

void refine_calplate_observation(const core::Image& image, const CalplateDescription& descr,
                                 const CameraParameters* camera, CalibrationObservation& obs) {
  if (camera != nullptr) {
    estimate_calplate_pose(*camera, descr.points, obs);
  }
  if (image.empty() || image.pixel_type() != core::PixelType::UInt8) return;
  const auto* pixels = static_cast<const std::uint8_t*>(image.data());
  if (pixels == nullptr) return;
  const int width = static_cast<int>(image.width());
  const int height = static_cast<int>(image.height());
  const int stride = static_cast<int>(image.stride());

  if (camera != nullptr) {
    fill_predicted_calplate_marks(pixels, width, height, stride, *camera, descr, obs);
    estimate_calplate_pose(*camera, descr.points, obs);
  }

  const Pose3d* pose = obs.initial_pose.has_value() ? &*obs.initial_pose : nullptr;
  const double r_fallback = 0.5 * median_nearest_spacing(obs.rows, obs.columns);
  for (std::size_t k = 0; k < obs.indices.size(); ++k) {
    if (obs.indices[k] < 0) continue;
    const auto i = static_cast<std::size_t>(obs.indices[k]);
    double r_px = r_fallback;
    if (camera != nullptr && pose != nullptr && i < descr.points.size() && i < descr.radii.size()) {
      const double rp = projected_mark_radius_px(*camera, *pose, descr.points[i], descr.radii[i]);
      if (rp > 1.2) r_px = rp;
    }
    if (!(r_px >= 1.5)) continue;
    r_px = std::min(r_px, 64.0);
    double nr = obs.rows[k];
    double nc = obs.columns[k];
    if (refine_mark_outer_edge_ellipse(pixels, width, height, stride, descr.light_on_dark,
                                       obs.rows[k], obs.columns[k], r_px, nr, nc)) {
      obs.rows[k] = nr;
      obs.columns[k] = nc;
    }
  }
}

}  // namespace mv::calibration
