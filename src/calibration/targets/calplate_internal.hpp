#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include <calibration/targets/calplate.hpp>

namespace mv::calibration::calplate_detail {

struct Blob {
  double row{};
  double col{};
  double hole_score{};
  bool hole{false};
  bool clipped{false};
};

struct Vec2 {
  double x{};
  double y{};
};

struct Axial {
  int q{};
  int r{};
  bool ok{false};
};

inline constexpr int kHexDq[6] = {1, 0, -1, -1, 0, 1};
inline constexpr int kHexDr[6] = {0, 1, 1, 0, -1, -1};
inline constexpr double kPi = 3.14159265358979323846;
inline constexpr double kHoleScoreMark = 15.0;        // 比较内部与平均灰度，判断斑点是否有孔。
inline constexpr double kHoleScoreFinder = 8.0;       // 定位中心候选的最小孔洞评分。
inline constexpr double kOuterEdgeRayLo = 0.85;       // 径向搜索起点，以标记半径比例表示。
inline constexpr double kOuterEdgeRayHi = 1.25;       // 径向搜索终点，以标记半径比例表示。
inline constexpr int kOuterEdgeRays = 32;             // 每个标记周围的射线数。
inline constexpr std::size_t kOuterEdgeMinRays = 16;  // 实测标记。
inline constexpr std::size_t kFillMinRays = 8;        // 预测补齐标记，使用较宽松条件。
inline constexpr double kFillCenterInsetPx =
    2.0;  // HALCON 保留中心在图像内的标记；双线性采样约需 2 px 边距。
inline constexpr double kFillAcceptInsetFrac = 0.015;  // 拒绝距离图像边框过近的拟合中心。

inline void hex_neighbor_rc(int row, int col, int dir, int& nr, int& nc) {
  // dir：0=E、1=NE、2=SE、3=W、4=SW、5=NW；even-r 偏移，偶数行右移。
  static constexpr int kEven[6][2] = {{0, 1}, {-1, 1}, {1, 1}, {0, -1}, {1, 0}, {-1, 0}};
  static constexpr int kOdd[6][2] = {{0, 1}, {-1, 0}, {1, 0}, {0, -1}, {1, -1}, {-1, -1}};
  const auto& d = (row % 2 == 0) ? kEven[dir] : kOdd[dir];
  nr = row + d[0];
  nc = col + d[1];
}

bool solve3(double A[3][3], const double b[3], double x[3]);
bool solve5(double A[5][5], const double b[5], double x[5]);

int otsu_threshold(const std::uint8_t* pixels, std::size_t width, std::size_t height,
                   std::size_t stride);

bool gray_centroid(const std::uint8_t* pixels, int width, int height, int stride, bool light,
                   double init_row, double init_col, double mark_radius_px, double& out_row,
                   double& out_col);

std::vector<Blob> extract_blobs(const std::uint8_t* pixels, std::size_t width, std::size_t height,
                                std::size_t stride, bool light, double threshold,
                                std::size_t min_area, std::size_t max_area);

}  // namespace mv::calibration::calplate_detail
