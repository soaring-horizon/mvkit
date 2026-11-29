// Copyright 2026 MVKit contributors
// SPDX-License-Identifier: Apache-2.0
#include "model/document.hpp"

#include <QFileInfo>
#include <QJsonArray>
#include <QStringList>
#include <QTransform>
#include <algorithm>
#include <climits>
#include <cmath>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <vector>

#include "model/input_data.hpp"
#include "operators/detection_tools.hpp"
#include "operators/image_processing.hpp"
#include "operators/operator_registry.hpp"
#include "operators/range_model.hpp"

namespace workbench {
namespace {
[[noreturn]] void invalid(const QString& message) {
  throw std::runtime_error(message.toUtf8().constData());
}

struct Plane {
  const unsigned char* data;
  std::size_t stride;
  mv::MvPixelType type;
};

template <class T>
double sample(const Plane& plane, int row, int column) {
  T value;
  std::memcpy(&value,
              plane.data + static_cast<std::size_t>(row) * plane.stride +
                  static_cast<std::size_t>(column) * sizeof(T),
              sizeof(T));
  return static_cast<double>(value);
}

double sample(const Plane& p, int r, int c) {
  switch (p.type) {
    case mv::MvPixelType::UInt8:
      return sample<std::uint8_t>(p, r, c);
    case mv::MvPixelType::UInt16:
      return sample<std::uint16_t>(p, r, c);
    case mv::MvPixelType::Int16:
      return sample<std::int16_t>(p, r, c);
    case mv::MvPixelType::Int32:
      return sample<std::int32_t>(p, r, c);
    case mv::MvPixelType::Float32:
      return sample<float>(p, r, c);
  }
  invalid(QStringLiteral("不支持的像素类型"));
}
}  // namespace

bool multiViewInput(const Parameters& p) {
  return p.algorithm == Algorithm::ImageInput && p.options.value("inputMode").toInt() == 1;
}

QString outputType(const Parameters& p) {
  return xyzInput(p)         ? QString("PointCloud")
         : multiViewInput(p) ? QString("MultiView")
                             : operatorDefinition(p.algorithm).output;
}

bool needsSecondInput(const Parameters& p) {
  return p.algorithm == Algorithm::StereoRectify || p.algorithm == Algorithm::StereoDisparity ||
         p.algorithm == Algorithm::StereoReconstruct || p.algorithm == Algorithm::DisparityFilter ||
         p.algorithm == Algorithm::Measure && p.options.value("mode").toInt() != 0 ||
         (p.algorithm == Algorithm::CloudMeasure && p.options.value("mode").toInt() == 3) ||
         p.algorithm == Algorithm::PlaneMeasure ||
         p.algorithm == Algorithm::CloudSelect && p.options.value("selection").toInt() == 1 ||
         p.algorithm == Algorithm::RegionBoolean && p.options.value("operation").toInt() != 0;
}

std::optional<std::pair<double, double>> Parameters::shapeSearchScale() const {
  if (algorithm != Algorithm::ShapeMatch) return std::nullopt;
  const auto lowerBound = options.value("scaleMin");
  const auto upperBound = options.value("scaleMax");
  if (lowerBound.isUndefined() && upperBound.isUndefined()) return std::nullopt;
  if (!lowerBound.isDouble() || !upperBound.isDouble())
    invalid(QStringLiteral("查找比例上下限须成对设置为数值"));
  const double low = lowerBound.toDouble(), high = upperBound.toDouble();
  if (!std::isfinite(low) || !std::isfinite(high) || low <= 0 || high < low)
    invalid(QStringLiteral("查找比例须为有限正数，且下限不大于上限"));
  return std::pair{low, high};
}

void Parameters::validateOptions() const {
  if (options.size() > 24) invalid(QStringLiteral("工具参数过多"));
  for (auto it = options.begin(); it != options.end(); ++it) {
    if (it.key() == "field") {
      // Keys belong to the selected upstream output, not a global metric
      // whitelist. Execution checks existence on the actual selected object.
      const auto key = it.value().toString();
      const bool identifier = std::all_of(key.begin(), key.end(), [](QChar c) {
        return c >= QLatin1Char('a') && c <= QLatin1Char('z') ||
               c >= QLatin1Char('A') && c <= QLatin1Char('Z') ||
               c >= QLatin1Char('0') && c <= QLatin1Char('9') || c == QLatin1Char('_');
      });
      if (!it.value().isString() || key.isEmpty() || key.size() > 64 || !identifier)
        invalid(QStringLiteral("命名数值无效"));
    } else if (it.key() == "viewRoles" && multiViewInput(*this)) {
      const auto roles = it.value().toArray();
      if (!it.value().isArray() || roles.size() < 2 || roles.size() > 8)
        invalid(QStringLiteral("多视输出名称无效"));
      QStringList names;
      for (const auto& role : roles) {
        const auto name = role.toString();
        if (!role.isString() || name.isEmpty() || name.size() > 128 || names.contains(name))
          invalid(QStringLiteral("多视输出名称无效"));
        names.append(name);
      }
    } else if (it.key() == "binding" && sourceTool(algorithm)) {
      const auto key = it.value().toString();
      if (!it.value().isString() || key.isEmpty() || key.size() > 128 || key.contains('\n') ||
          key.contains('\r'))
        invalid(QStringLiteral("样本输入列名无效"));
    } else if (!it.value().isDouble())
      invalid(QStringLiteral("工具参数类型无效"));
    if (it.value().isDouble() && !std::isfinite(it.value().toDouble()))
      invalid(QStringLiteral("参数必须为有限数值"));
  }
  shapeSearchScale();
}

void Parameters::validate() const {
  operatorDefinition(algorithm);
  validateOptions();
  if (xyzInput(*this) && options.value("xyzUnit").toDouble(0) != 0 &&
      options.value("xyzUnit").toDouble(0) != 1)
    invalid(QStringLiteral("XYZ 单位须为 m 或 mm"));
  if ((algorithm == Algorithm::ImageInput && options.contains("inputMode") &&
       options["inputMode"].toDouble() != 0 && options["inputMode"].toDouble() != 1 &&
       options["inputMode"].toDouble() != 2) ||
      (algorithm == Algorithm::StereoRectify && options.contains("multiView") &&
       options["multiView"].toDouble() != 0 && options["multiView"].toDouble() != 1))
    invalid(QStringLiteral("输入模式无效"));
  if (optionTool(algorithm)) {
    if (algorithm == Algorithm::StructuredImage) {
      const double component = options.value("component").toDouble(0);
      if (component < 0 || component > 6 || component != std::floor(component))
        invalid(QStringLiteral("结构光图像分量无效"));
    }
    if (algorithm == Algorithm::StructuredDecode) {
      const auto contrast = options.value("minContrast").toDouble(10);
      const auto amplitude = options.value("minAmplitude").toDouble(2);
      if (contrast < 0 || contrast > 255 || contrast != std::floor(contrast) || amplitude < 0 ||
          amplitude > 255)
        invalid(QStringLiteral("结构光质量阈值须在 0–255 内，对比度为整数"));
    }
    if (algorithm == Algorithm::StereoImage || algorithm == Algorithm::CloudSelect) {
      const auto key = algorithm == Algorithm::StereoImage ? "component" : "selection";
      const auto value = options.value(key).toDouble(0);
      if (value < 0 || value > 1 || value != std::floor(value))
        invalid(QStringLiteral("图像分量或点云选择方式无效"));
    }
    validateDetection(*this);
    validateProcessing(*this);
    auto val = [&](const char* key, double def) {
      return options.value(key).toDouble(def);
    };
    if (algorithm == Algorithm::ContourFilter &&
        (val("minLength", 0) < 0 || val("minLength", 0) > val("maxLength", 1e9)))
      invalid(QStringLiteral("轮廓长度下限须不大于上限"));
    if ((algorithm == Algorithm::LineFit || algorithm == Algorithm::CircleFit ||
         algorithm == Algorithm::EllipseFit) &&
        (val("maxRms", 3) < 0 || val("minArc", 60) < 0 || val("minArc", 60) > 360))
      invalid(QStringLiteral("残差及圆弧覆盖角度无效"));
    if (algorithm == Algorithm::RectangleFit && (val("maxRms", 3) < 0 || val("maxRms", 3) > 1e6 ||
                                                 val("method", 0) < 0 || val("method", 0) > 2))
      invalid(QStringLiteral("矩形拟合方法或残差上限无效"));
    if (val("qualityTolerance", 1) <= 0 || val("qualityTolerance", 1) > 1e6)
      invalid(QStringLiteral("质量显示容差无效"));
    if (algorithm == Algorithm::ContourProcess &&
        (val("relativeGap", .1) < 0 || val("relativeGap", .1) > 100 || val("operation", 0) < 0 ||
         val("operation", 0) > 4 || val("operation", 0) != std::floor(val("operation", 0)) ||
         val("smooth", 5) < 3 || val("smooth", 5) > 101 || int(val("smooth", 5)) % 2 == 0 ||
         val("distance", 2) <= 0 || val("distance", 2) > 1e6 || val("shift", 2) < 0 ||
         val("shift", 2) > 1e6 || val("angle", 10) < 0 || val("angle", 10) > 180))
      invalid(QStringLiteral("轮廓处理参数无效"));
    if (algorithm == Algorithm::Judge && val("lower", 0) > val("upper", 100))
      invalid(QStringLiteral("公差下限须不大于上限"));
    for (auto key : {"mode", "method", "sort", "closed", "take", "smooth", "operation"})
      if (val(key, 0) != std::floor(val(key, 0))) invalid(QStringLiteral("选项和数量须为整数"));
    if (val("take", 0) < 0 || val("take", 0) > 10000 || val("borderMargin", 0) < 0 ||
        val("borderMargin", 0) > 20)
      invalid(QStringLiteral("轮廓数量或边缘宽度无效"));
    for (auto key : {"objectA", "objectB"})
      if (val(key, 1) < 1 || val(key, 1) > 10000 || val(key, 1) != std::floor(val(key, 1)))
        invalid(QStringLiteral("对象编号须为 1–10000 的整数"));
    if (algorithm < Algorithm::ImageMorph &&
        (val("mode", 0) < 0 || val("mode", 0) > (algorithm == Algorithm::RegionFeatures ? 9 : 5) ||
         val("method", 0) < 0 || val("method", 0) > 2 || val("sort", 0) < 0 || val("sort", 0) > 3 ||
         val("closed", 0) < 0 || val("closed", 0) > 2))
      invalid(QStringLiteral("工具配置类型无效"));
  }
  if ((algorithm == Algorithm::Filter &&
       (filter < 0 || filter > 2 || mask < 3 || mask > 31 || mask % 2 == 0)) ||
      (algorithm == Algorithm::Gray && (gray < 0 || gray > 1)))
    invalid(QStringLiteral("滤波窗口须为 3–31 的奇数，且配置类型有效"));
  if ((algorithm == Algorithm::ShapeMatch || algorithm == Algorithm::NccMatch) &&
      (!std::isfinite(score) || score < 0 || score > 1 || matches < 1 || matches > 100 ||
       !std::isfinite(angleStart) || !std::isfinite(angleExtent) || angleStart < -180 ||
       angleStart > 180 || angleExtent < 0 || angleExtent > 360))
    invalid(QStringLiteral("匹配得分须为 0–1，数量 1–100，角度范围 0–360 度"));
  if (algorithm == Algorithm::Regions) {
    const double method = options.value("thresholdMethod").toDouble(0);
    const double window = options.value("localWindow").toDouble(31);
    const double offset = options.value("localOffset").toDouble(8);
    const double dark = options.value("dark").toDouble(0);
    if (method < 0 || method > 2 || method != std::floor(method) ||
        (method != 0 && dark != 0 && dark != 1) ||
        (method == 2 && (window < 3 || window > 255 || window != std::floor(window) ||
                         int(window) % 2 == 0 || offset < 0 || offset > 65535)))
      invalid(QStringLiteral("阈值选项无效，局部窗口须为 3–255 的奇数"));
  }
  if (algorithm == Algorithm::Regions && options.value("thresholdMethod").toInt() == 0 &&
      (!std::isfinite(minimum) || !std::isfinite(maximum) || minimum > maximum ||
       minimum < -2147483648.0 || maximum > 2147483647.0))
    invalid(QStringLiteral("灰度上下限须在 int32 范围内，且下限 ≤ 上限"));
  if (algorithm == Algorithm::Regions && (!std::isfinite(opening) || opening < 0 || opening > 100))
    invalid(QStringLiteral("开运算半径须在 0–100 之间（0 表示关闭）"));
  if (algorithm == Algorithm::Regions &&
      (!std::isfinite(minimumArea) || minimumArea < 0 || minimumArea > 1e12))
    invalid(QStringLiteral("最小面积须在 0–10¹² 之间"));
  if (algorithm == Algorithm::Edges && (!std::isfinite(sigma) || sigma < 0.3 || sigma > 10 ||
                                        edgeLow < 0 || edgeLow > edgeHigh || edgeHigh > 65535))
    invalid(QStringLiteral("Canny 参数须满足 0.3 ≤ Alpha ≤ 10，0 ≤ Low ≤ High ≤ 65535"));
}

QString pixelTypeText(mv::MvPixelType type) {
  switch (type) {
    case mv::MvPixelType::UInt8:
      return "byte";
    case mv::MvPixelType::UInt16:
      return "uint2";
    case mv::MvPixelType::Int16:
      return "int2";
    case mv::MvPixelType::Int32:
      return "int4";
    case mv::MvPixelType::Float32:
      return "real";
  }
  return "unknown";
}

Preview makePreview(const mv::MvImage& image) {
  if (image.CountObj() != 1 || (image.Channels() != 1 && image.Channels() != 3))
    invalid(QStringLiteral("工作台当前显示单张灰度或 RGB 图像"));
  if (image.Width() > INT_MAX || image.Height() > INT_MAX)
    invalid(QStringLiteral("图像尺寸超出显示范围"));
  const int width = static_cast<int>(image.Width()), height = static_cast<int>(image.Height());
  std::vector<Plane> planes;
  bool byteOnly = true;
  for (std::size_t i = 0; i < image.Channels(); ++i) {
    planes.push_back(
        {static_cast<const unsigned char*>(image.Data(i)), image.Stride(i), image.Type(i)});
    byteOnly &= image.Type(i) == mv::MvPixelType::UInt8;
  }
  double minimum = 0, maximum = 255;
  if (!byteOnly) {
    minimum = std::numeric_limits<double>::infinity();
    maximum = -minimum;
    for (const auto& plane : planes)
      for (int r = 0; r < height; ++r)
        for (int c = 0; c < width; ++c) {
          const double v = sample(plane, r, c);
          if (std::isfinite(v)) {
            minimum = std::min(minimum, v);
            maximum = std::max(maximum, v);
          }
        }
    if (!std::isfinite(minimum)) {
      minimum = 0;
      maximum = 0;
    }
  }
  QImage result(width, height, QImage::Format_RGB888);
  if (result.isNull()) invalid(QStringLiteral("无法分配图像显示缓冲区"));
  if (byteOnly) {
    // byte pixels already occupy the display range. Avoid three floating
    // point conversions, finite checks and rounding operations per pixel.
    if (planes.size() == 1) {
      const QImage gray(planes[0].data, width, height, int(planes[0].stride),
                        QImage::Format_Grayscale8);
      result = gray.convertToFormat(QImage::Format_RGB888);
    } else {
      for (int r = 0; r < height; ++r) {
        auto* out = result.scanLine(r);
        const auto* red = planes[0].data + r * planes[0].stride;
        const auto* green = planes[1].data + r * planes[1].stride;
        const auto* blue = planes[2].data + r * planes[2].stride;
        for (int c = 0; c < width; ++c) {
          out[c * 3] = red[c];
          out[c * 3 + 1] = green[c];
          out[c * 3 + 2] = blue[c];
        }
      }
    }
    if (result.isNull()) invalid(QStringLiteral("无法分配图像显示缓冲区"));
    return {result, QStringLiteral("原始 byte 显示")};
  }
  for (int r = 0; r < height; ++r) {
    auto* out = result.scanLine(r);
    for (int c = 0; c < width; ++c)
      for (int channel = 0; channel < 3; ++channel) {
        const double v = sample(planes[planes.size() == 1 ? 0 : channel], r, c);
        const double mapped = !std::isfinite(v) || maximum == minimum
                                  ? 0
                                  : (v - minimum) * 255.0 / (maximum - minimum);
        out[c * 3 + channel] =
            static_cast<unsigned char>(std::clamp(std::round(mapped), 0.0, 255.0));
      }
  }
  return {result, byteOnly ? QStringLiteral("原始 byte 显示")
                           : QStringLiteral("仅显示映射 [%1, %2] → [0, 255]；非有限值显示为黑色")
                                 .arg(minimum, 0, 'g', 6)
                                 .arg(maximum, 0, 'g', 6)};
}

QString pixelText(const mv::MvImage& image, int row, int column) {
  if (row < 0 || column < 0 || row >= static_cast<int>(image.Height()) ||
      column >= static_cast<int>(image.Width()))
    return {};
  QStringList values;
  for (std::size_t i = 0; i < image.Channels(); ++i) {
    const Plane plane{static_cast<const unsigned char*>(image.Data(i)), image.Stride(i),
                      image.Type(i)};
    values << QString::number(sample(plane, row, column), 'g', 9);
  }
  return values.join(", ");
}

void validateRoi(const Roi& roi, int width, int height) {
  if (roi.kind == RoiKind::None) return;
  const auto& b = roi.bounds;
  if ((int(roi.kind) < 1 || int(roi.kind) > 4) || !std::isfinite(b.x()) || !std::isfinite(b.y()) ||
      !std::isfinite(b.width()) || !std::isfinite(b.height()) || !std::isfinite(roi.angle) ||
      std::abs(roi.angle) > 180 || !std::isfinite(roi.innerRatio) || roi.innerRatio <= 0 ||
      roi.innerRatio >= 1 || b.width() < 1 || b.height() < 1 || b.left() < 0 || b.top() < 0 ||
      b.right() > width - 1 || b.bottom() > height - 1 ||
      ((roi.kind == RoiKind::Circle || roi.kind == RoiKind::Annulus) &&
       std::abs(b.width() - b.height()) > 1e-6))
    invalid(QStringLiteral("ROI 必须位于图像内，宽高至少为 1；圆 ROI 的宽高须相等"));
}

mv::MvRegion makeRegion(const Roi& roi) {
  mv::MvRegion region;
  if (roi.kind == RoiKind::Rectangle)
    region.GenRectangle1(roi.bounds.top(), roi.bounds.left(), roi.bounds.bottom(),
                         roi.bounds.right());
  else if (roi.kind == RoiKind::RotatedRectangle)
    region.GenRectangle2(roi.bounds.center().y(), roi.bounds.center().x(),
                         -roi.angle * 3.14159265358979323846 / 180, roi.bounds.width() / 2,
                         roi.bounds.height() / 2);
  else if (roi.kind == RoiKind::Annulus) {
    region.GenCircle(roi.bounds.center().y(), roi.bounds.center().x(), roi.bounds.width() / 2);
    mv::MvRegion inner;
    inner.GenCircle(roi.bounds.center().y(), roi.bounds.center().x(),
                    roi.bounds.width() / 2 * roi.innerRatio);
    region = region.Difference(inner);
  } else if (roi.kind == RoiKind::Circle)
    region.GenCircle(roi.bounds.center().y(), roi.bounds.center().x(), roi.bounds.width() / 2);
  else
    invalid(QStringLiteral("没有有效 ROI"));
  return region;
}

mv::MvRegion regionMask(const mv::MvRegion& regions) {
  if (regions.CountObj()) return regions.Union1();
  mv::MvRegion empty;
  empty.GenRegionRuns(mv::MvTuple{}, mv::MvTuple{}, mv::MvTuple{});
  return empty;
}

Document loadImage(const QString& path) {
  Document document;
  document.imagePath = QFileInfo(path).absoluteFilePath();
  document.coordinateFrame = document.imagePath;
  document.image = readInputImage(document.imagePath);
  document.pixelKey = referenceImageKey(document.image);
  const auto preview = makePreview(document.image);
  document.preview = preview.image;
  document.displayMapping = preview.mapping;
  return document;
}

QPainterPath roiPath(const Roi& roi) {
  QPainterPath path;
  if (roi.kind == RoiKind::Rectangle || roi.kind == RoiKind::RotatedRectangle)
    path.addRect(roi.bounds);
  else if (roi.kind == RoiKind::Circle || roi.kind == RoiKind::Annulus)
    path.addEllipse(roi.bounds);
  if (roi.kind == RoiKind::Annulus) {
    const auto c = roi.bounds.center();
    double r = roi.bounds.width() / 2 * roi.innerRatio;
    path.addEllipse(c, r, r);
    path.setFillRule(Qt::OddEvenFill);
  }
  if (roi.kind == RoiKind::RotatedRectangle) {
    QTransform t;
    t.translate(roi.bounds.center().x(), roi.bounds.center().y());
    t.rotate(roi.angle);
    t.translate(-roi.bounds.center().x(), -roi.bounds.center().y());
    path = t.map(path);
  }
  return path;
}

QString roiText(const Roi& roi) {
  if (roi.kind == RoiKind::None) return QStringLiteral("全图");
  const auto& b = roi.bounds;
  if (roi.kind == RoiKind::RotatedRectangle)
    return QStringLiteral("旋转矩形 · 中心 (%1, %2) · %3 × %4 · %5°")
        .arg(b.center().y(), 0, 'f', 1)
        .arg(b.center().x(), 0, 'f', 1)
        .arg(b.width(), 0, 'f', 1)
        .arg(b.height(), 0, 'f', 1)
        .arg(roi.angle, 0, 'f', 1);
  if (roi.kind == RoiKind::Annulus)
    return QStringLiteral("环形 · 内半径 %1 / 外半径 %2 px")
        .arg(b.width() / 2 * roi.innerRatio, 0, 'f', 1)
        .arg(b.width() / 2, 0, 'f', 1);
  if (roi.kind == RoiKind::Circle)
    return QStringLiteral("圆 · Row %1 / Col %2 / R %3")
        .arg(b.center().y(), 0, 'f', 1)
        .arg(b.center().x(), 0, 'f', 1)
        .arg(b.width() / 2, 0, 'f', 1);
  return QStringLiteral("矩形 · (%1, %2) – (%3, %4)")
      .arg(b.top(), 0, 'f', 0)
      .arg(b.left(), 0, 'f', 0)
      .arg(b.bottom(), 0, 'f', 0)
      .arg(b.right(), 0, 'f', 0);
}
}  // namespace workbench
