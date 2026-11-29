// Copyright 2026 MVKit contributors
// SPDX-License-Identifier: Apache-2.0
// Analytic distances and residuals use Euclidean geometry, independently
// derived here; fitting uses MVKit's existing public XLD API.
#include <QElapsedTimer>
#include <QTransform>
#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <string_view>

#include "operators/calibration_tools.hpp"
#include "operators/fitting_quality.hpp"
#include "operators/operator_registry.hpp"
#include "operators/spatial_operators.hpp"
#include "runtime/execution.hpp"

namespace workbench {
namespace {

constexpr double kPi = 3.14159265358979323846;

[[noreturn]] void fail(const char* message) {
  throw std::runtime_error(message);
}

double optionDouble(const QJsonObject& options, const char* key, double fallback) {
  return options.value(QLatin1String(key)).toDouble(fallback);
}

double length(QPointF p) {
  return std::hypot(p.x(), p.y());
}

double dot(QPointF a, QPointF b) {
  return a.x() * b.x() + a.y() * b.y();
}

double arcCoverage(double start, double end, const mv::MvString& order) {
  constexpr double turn = 2 * kPi;
  double span = std::string_view(order.Text()) == "negative" ? start - end : end - start;
  // The fitters encode a closed contour as [0, 2*pi]. Keep that full turn.
  if (span < 0) span += turn;
  return span / turn * 360;
}

QPointF projection(QPointF p, const ResultObject& line) {
  const auto v = line.second - line.first;
  if (dot(v, v) < 1e-16) fail("直线退化，无法计算距离");
  return line.first + v * (dot(p - line.first, v) / dot(v, v));
}

const ResultObject& requireObject(const NodeOutput* input, int index) {
  if (!input || input->state != NodeState::Success)
    fail("未连接有效的类型化输入，请连接上游并选择对象");
  if (index < 1 || index > input->objects.size())
    fail("所选对象编号不存在，请筛选轮廓或调整对象编号");
  return input->objects[index - 1];
}

bool isContourOperator(Algorithm algorithm) {
  return algorithm == Algorithm::ContourFilter || algorithm == Algorithm::LineFit ||
         algorithm == Algorithm::CircleFit || algorithm == Algorithm::EllipseFit ||
         algorithm == Algorithm::RectangleFit || algorithm == Algorithm::ContourProcess;
}

mv::MvXLDCont extractStageContours(const Document& stage, const NodeOutput* input) {
  if (input) return input->contours;
  // Explicit independent test source, shown in the parameter panel.
  const auto& p = stage.parameters;
  auto image = stage.image.Channels() == 3
                   ? stage.image.FullDomain().Rgb1ToGray().ReduceDomain(stage.image.GetDomain())
                   : stage.image;
  return image.EdgesSubPix("canny", p.sigma, p.edgeLow, p.edgeHigh);
}

mv::MvXLDCont applyContourProcess(const mv::MvXLDCont& contours, const QJsonObject& options) {
  const int operation = int(optionDouble(options, "operation", 0));
  const int smooth = int(optionDouble(options, "smooth", 5));
  const double distance = optionDouble(options, "distance", 2);
  const double gap = optionDouble(options, "relativeGap", .1);
  const double shift = optionDouble(options, "shift", 2);
  const double angleRad = optionDouble(options, "angle", 10) * kPi / 180;

  switch (operation) {
    case 0:
      return contours.SmoothContoursXld(smooth);
    case 1:
      return contours.SegmentContoursXld("lines_circles", smooth, distance, distance * 2);
    case 2:
      return contours.UnionAdjacentContoursXld(distance, gap, "attr_keep");
    case 3:
      return contours.UnionCollinearContoursXld(distance, gap, shift, angleRad, "attr_keep");
    default:
      return contours.UnionCocircularContoursXld(angleRad, angleRad, angleRad, distance, shift,
                                                 shift, "false", 5);
  }
}

mv::MvXLDCont clipContoursToInterior(const mv::MvXLDCont& contours, const mv::MvRegion& domain,
                                     double borderMargin, QVector<int>& sourceObjects) {
  if (!domain.CountObj()) fail("缺少有效定义域，无法排除范围边缘");
  const auto interior = domain.ErosionCircle(borderMargin);
  mv::MvXLDCont clipped;
  int pieces = 0;
  std::size_t processed = 0;

  for (std::int64_t i = 1; i <= contours.CountObj(); ++i) {
    mv::MvTuple rows, cols, rr, cc;
    contours.SelectObj(i).GetContourXld(&rows, &cols);
    if ((processed += rows.Length()) > 2000000) fail("轮廓点超过预算");
    auto flush = [&] {
      if (rr.Length() > 1) {
        mv::MvXLDCont piece;
        piece.GenContourPolygonXld(rr, cc);
        clipped = pieces++ ? clipped.ConcatObj(piece) : piece;
        sourceObjects.append(int(i));
      }
      rr = {};
      cc = {};
    };
    for (std::size_t j = 0; j < rows.Length(); ++j) {
      if (interior.TestRegionPoint(std::int64_t(std::llround(rows.D(j))),
                                   std::int64_t(std::llround(cols.D(j))))) {
        rr.Append(rows.D(j));
        cc.Append(cols.D(j));
      } else {
        flush();
      }
    }
    flush();
  }
  return clipped;
}

struct ContourCandidate {
  int index = 0;
  double length = 0;
  QPointF center;
};

QVector<ContourCandidate> collectContourCandidates(const mv::MvXLDCont& contours,
                                                   const Parameters& parameters) {
  const int count = int(contours.CountObj());
  if (count > 10000) fail("轮廓超过 10000 个，请先缩小范围");
  const auto& options = parameters.options;
  const bool filtering = parameters.algorithm == Algorithm::ContourFilter;

  QVector<ContourCandidate> items;
  std::size_t budget = 0;
  for (int i = 1; i <= count; ++i) {
    const auto contour = contours.SelectObj(i);
    mv::MvTuple rows, cols;
    contour.GetContourXld(&rows, &cols);
    if ((budget += rows.Length()) > 2000000) fail("轮廓点超过 200 万，请缩小范围");
    const double len = contour.LengthXld().D();
    QRectF bounds;
    for (std::size_t j = 0; j < rows.Length(); ++j) {
      const QPointF pt(cols.D(j), rows.D(j));
      bounds = j == 0 ? QRectF(pt, QSizeF(.00001, .00001))
                      : bounds.united(QRectF(pt, QSizeF(.00001, .00001)));
    }
    const bool closed =
        rows.Length() > 2 && length(QPointF(cols.D(0) - cols.D(cols.Length() - 1),
                                            rows.D(0) - rows.D(rows.Length() - 1))) <= 2.;
    if (filtering) {
      const double minLen = optionDouble(options, "minLength", 0);
      const double maxLen = optionDouble(options, "maxLength", 1e9);
      const int closedMode = int(optionDouble(options, "closed", 0));
      if (len < minLen || len > maxLen || (closedMode == 1 && !closed) ||
          (closedMode == 2 && closed)) {
        continue;
      }
    }
    items.append({i, len, bounds.center()});
  }

  const int sort = int(optionDouble(options, "sort", 0));
  if (filtering && sort) {
    std::stable_sort(items.begin(), items.end(),
                     [sort](const ContourCandidate& x, const ContourCandidate& y) {
                       return sort == 1   ? x.length > y.length
                              : sort == 2 ? x.center.x() < y.center.x()
                                          : x.center.y() < y.center.y();
                     });
  }
  const int take = int(optionDouble(options, "take", 0));
  if (filtering && take > 0 && items.size() > take) items.resize(take);
  return items;
}

void fitRectangleObject(const mv::MvXLDCont& contour, ResultObject& result, int method) {
  double row, column, phi, halfLength, halfWidth;
  mv::MvString order;
  contour.FitRectangle2ContourXld(method == 0   ? "regression"
                                  : method == 1 ? "huber"
                                                : "tukey",
                                  -1, 2., 0, 5, 2., &row, &column, &phi, &halfLength, &halfWidth,
                                  &order);
  if (!std::isfinite(row) || !std::isfinite(column) || !std::isfinite(phi) ||
      !std::isfinite(2 * halfLength) || !std::isfinite(2 * halfWidth) || halfLength < halfWidth ||
      halfWidth <= 0)
    fail("矩形拟合退化，请检查轮廓是否包含四条边");
  result.type = "Rectangle";
  result.label = QStringLiteral("矩形长边");
  result.center = {column, row};
  result.angle = -phi * 180 / kPi;
  result.measure = 2 * halfLength;
  result.unit = "px";
  result.values["longSide"] = result.measure;
  result.values["shortSide"] = 2 * halfWidth;
  result.values["angle"] = result.angle;
  QPainterPath local;
  local.addRect(-halfLength, -halfWidth, result.measure, 2 * halfWidth);
  QTransform pose;
  pose.translate(column, row);
  pose.rotate(result.angle);
  result.overlay = pose.map(local);
}

void fitLineObject(const mv::MvXLDCont& contour, const mv::MvTuple& rows, const mv::MvTuple& cols,
                   int method, ResultObject& result) {
  double r1, c1, r2, c2, nr, nc, d;
  contour.FitLineContourXld(method == 0   ? "regression"
                            : method == 1 ? "huber"
                                          : "tukey",
                            -1, 0, 5, 2., &r1, &c1, &r2, &c2, &nr, &nc, &d);
  // Public fit endpoints project original first/last samples; a closed contour
  // may coincide there. Display the full projected sample extent.
  const QPointF base(c1, r1), tangent(nr, -nc);
  double lo = 1e300, hi = -1e300;
  for (std::size_t j = 0; j < rows.Length(); ++j) {
    const double t = dot(QPointF(cols.D(j), rows.D(j)) - base, tangent);
    lo = std::min(lo, t);
    hi = std::max(hi, t);
  }
  result.type = "Line";
  result.label = QStringLiteral("直线长度");
  result.first = base + tangent * lo;
  result.second = base + tangent * hi;
  result.center = (result.first + result.second) / 2.;
  result.measure = length(result.second - result.first);
  result.unit = "px";
  if (result.measure < 1e-8) fail("拟合直线退化");
  result.angle =
      std::atan2(result.second.y() - result.first.y(), result.second.x() - result.first.x()) * 180 /
      kPi;
  result.values["length"] = result.measure;
  result.values["angle"] = result.angle;
  result.values["x1"] = result.first.x();
  result.values["y1"] = result.first.y();
  result.values["x2"] = result.second.x();
  result.values["y2"] = result.second.y();
  result.overlay.moveTo(result.first);
  result.overlay.lineTo(result.second);
}

void fitEllipseObject(const mv::MvXLDCont& contour, std::size_t sampleCount, int method,
                      double minArc, ResultObject& result, QString& errorOut) {
  if (sampleCount > 200000) fail("椭圆拟合超过 20 万采样点，请先精简轮廓");
  double row, col, phi, major, minor, start, end;
  mv::MvString order;
  contour.FitEllipseContourXld(method == 0   ? "fitzgibbon"
                               : method == 1 ? "geohuber"
                                             : "geotukey",
                               -1, 2., 0, 200, 10, 2., &row, &col, &phi, &major, &minor, &start,
                               &end, &order);
  if (!std::isfinite(major) || !std::isfinite(minor) || major <= 0 || minor <= 0)
    fail("椭圆拟合退化");
  result.type = "Ellipse";
  result.label = QStringLiteral("椭圆长轴");
  result.center = {col, row};
  result.radius = major;
  result.radius2 = minor;
  result.angle = -phi * 180 / kPi;
  result.measure = 2 * major;
  result.unit = "px";
  result.values["majorDiameter"] = 2 * major;
  result.values["minorDiameter"] = 2 * minor;
  result.values["majorRadius"] = major;
  result.values["minorRadius"] = minor;
  result.values["angle"] = result.angle;
  result.values["arc"] = arcCoverage(start, end, order);
  if (result.values["arc"] < minArc)
    errorOut = QStringLiteral("椭圆弧覆盖不足，保留拟合证据供检查");
  QPainterPath local;
  local.addEllipse(QPointF(0, 0), major, minor);
  local.moveTo(-major, 0);
  local.lineTo(major, 0);
  local.moveTo(0, -minor);
  local.lineTo(0, minor);
  QTransform t;
  t.translate(col, row);
  t.rotate(result.angle);
  result.overlay = t.map(local);
}

void fitCircleObject(const mv::MvXLDCont& contour, int method, double minArc, ResultObject& result,
                     QString& errorOut) {
  double row, col, radius, start, end;
  mv::MvString order;
  contour.FitCircleContourXld(method == 0   ? "geometric"
                              : method == 1 ? "geohuber"
                                            : "geotukey",
                              -1, 2., 0, 5, 2., &row, &col, &radius, &start, &end, &order);
  if (!std::isfinite(radius) || radius <= 0) fail("圆拟合无效，请检查轮廓");
  const double arc = arcCoverage(start, end, order);
  result.type = "Circle";
  result.label = QStringLiteral("圆直径");
  result.center = {col, row};
  result.first = result.center;
  result.radius = radius;
  result.measure = 2 * radius;
  result.unit = "px";
  if (arc < minArc) errorOut = QStringLiteral("圆弧覆盖不足，保留拟合证据供检查");
  result.values["radius"] = radius;
  result.values["diameter"] = 2 * radius;
  result.values["arc"] = arc;
  result.overlay.addEllipse(result.center, radius, radius);
}

void executeContourTool(const Document& stage, const NodeOutput* input, Result& out) {
  const auto& p = stage.parameters;
  const auto& options = p.options;
  auto contours = extractStageContours(stage, input);
  if (p.algorithm == Algorithm::ContourProcess) {
    contours = applyContourProcess(contours, options);
  }
  QVector<int> sourceObjects;
  if (p.algorithm == Algorithm::ContourFilter && optionDouble(options, "borderMargin", 0) > 0) {
    const auto domain = input ? input->effectiveDomain : stage.image.GetDomain();
    contours = clipContoursToInterior(contours, domain, optionDouble(options, "borderMargin", 0),
                                      sourceObjects);
  }

  const auto items = collectContourCandidates(contours, p);
  const bool emitContours =
      p.algorithm == Algorithm::ContourFilter || p.algorithm == Algorithm::ContourProcess;

  for (const auto& item : items) {
    const auto contour = contours.SelectObj(item.index);
    mv::MvTuple rows, cols;
    contour.GetContourXld(&rows, &cols);
    ResultObject r;
    r.values["sourceObject"] = sourceObjects.value(item.index - 1, item.index);
    r.center = item.center;

    if (emitContours) {
      if (p.algorithm == Algorithm::ContourProcess) {
        r.values.remove("sourceObject");
        r.values["outputContour"] = item.index;
      }
      r.type = "XLD";
      r.measure = item.length;
      r.values["length"] = item.length;
      r.unit = "px";
      for (std::size_t j = 0; j < rows.Length(); ++j) {
        const QPointF pt(cols.D(j), rows.D(j));
        if (j == 0)
          r.overlay.moveTo(pt);
        else
          r.overlay.lineTo(pt);
      }
      out.contours = out.objects.isEmpty() ? contour : out.contours.ConcatObj(contour);
    } else {
      const auto minimumPoints = p.algorithm == Algorithm::LineFit        ? 2u
                                 : p.algorithm == Algorithm::RectangleFit ? 8u
                                                                          : 6u;
      if (rows.Length() < minimumPoints) fail("轮廓采样点不足，无法拟合；请先筛选轮廓");
      const int method = int(optionDouble(options, "method", 0));
      const double minArc = optionDouble(options, "minArc", 60);

      if (p.algorithm == Algorithm::RectangleFit)
        fitRectangleObject(contour, r, method);
      else if (p.algorithm == Algorithm::LineFit)
        fitLineObject(contour, rows, cols, method, r);
      else if (p.algorithm == Algorithm::EllipseFit)
        fitEllipseObject(contour, rows.Length(), method, minArc, r, out.error);
      else
        fitCircleObject(contour, method, minArc, r, out.error);

      fittingQuality(r, rows, cols, optionDouble(options, "qualityTolerance", 1));
      // Residual covers all input samples, including robust-fit outliers.
      if (r.values["rms"] > optionDouble(options, "maxRms", 3))
        out.error = QStringLiteral("拟合残差超过限制，已保留采样质量供检查；下游不执行");
      r.values["centerX"] = r.center.x();
      r.values["centerY"] = r.center.y();
      r.values["value"] = r.measure;
    }
    out.objects.append(r);
  }

  if (!emitContours && out.objects.isEmpty()) fail("没有可拟合轮廓，请检查边缘和筛选条件");
  out.measureName = p.algorithm == Algorithm::CircleFit      ? QStringLiteral("直径 / px")
                    : p.algorithm == Algorithm::RectangleFit ? QStringLiteral("矩形长边 / px")
                                                             : QStringLiteral("长度 / px");
}

void executeJudgeTool(const Parameters& parameters, const NodeOutput* input, Result& out) {
  const auto& options = parameters.options;
  const auto& x = requireObject(input, int(optionDouble(options, "objectA", 1)));
  const auto field = options.value("field").toString("value");
  if (!x.values.contains(field)) fail("所选命名数值不存在，请选择上游的有效输出");

  const double lower = optionDouble(options, "lower", 0);
  const double upper = optionDouble(options, "upper", 100);
  ResultObject r;
  r.center = x.center;
  r.overlay = x.overlay;
  r.type = "Verdict";
  r.measure = x.values[field];
  if (!std::isfinite(r.measure)) fail("测量结果不是有限数值");
  r.unit = fieldUnit(x, field);
  r.verdict = r.measure >= lower && r.measure <= upper ? 1 : 0;
  r.label = r.verdict ? "OK" : "NG";
  r.values["value"] = r.measure;
  r.values["lower"] = lower;
  r.values["upper"] = upper;
  out.measureName = QStringLiteral("判定数值 / %1").arg(r.unit);
  out.objects.append(r);
}

void executeMeasureTool(const Parameters& parameters, const NodeOutput* a, const NodeOutput* b,
                        Result& out) {
  const auto& options = parameters.options;
  const auto& x = requireObject(a, int(optionDouble(options, "objectA", 1)));
  const int mode = int(optionDouble(options, "mode", 0));

  ResultObject r;
  r.type = "Value";
  r.overlay = x.overlay;
  r.unit = "px";
  QPointF start = x.center, end = x.center;

  if (mode == 0) {
    if (x.type != "Circle") fail("直径测量的对象 A 必须为圆");
    r.measure = 2 * x.radius;
    start = x.center - QPointF(x.radius, 0);
    end = x.center + QPointF(x.radius, 0);
    r.label = QStringLiteral("直径");
  } else {
    const auto& y = requireObject(b, int(optionDouble(options, "objectB", 1)));
    r.overlay.addPath(y.overlay);
    if (mode == 1 || mode == 2) {
      if (x.type != "Circle" || y.type != "Line") fail("对象 A 须为圆，对象 B 须为无限直线");
      end = projection(x.center, y);
      r.measure = length(end - x.center);
      if (mode == 2) {
        r.measure = std::max(0., r.measure - x.radius);
        if (length(end - start) > 1e-10)
          start += (end - start) * (x.radius / length(end - start));
        else
          start = end;
      }
      r.label = mode == 1 ? QStringLiteral("圆心到直线") : QStringLiteral("圆周到直线");
    } else if (mode == 3) {
      end = y.center;
      r.measure = length(end - start);
      r.label = QStringLiteral("中心距");
    } else if (mode == 4) {
      if (x.type != "Line" || y.type != "Line") fail("夹角测量需要两条直线");
      const auto u = x.second - x.first, w = y.second - y.first;
      if (length(u) < 1e-8 || length(w) < 1e-8) fail("直线退化");
      r.measure =
          std::acos(std::clamp(std::abs(dot(u, w) / (length(u) * length(w))), 0., 1.)) * 180 / kPi;
      r.unit = QStringLiteral("°");
      r.label = QStringLiteral("锐夹角");
      end = y.center;
    } else {
      if (x.type != "Circle" || y.type != "Circle") fail("圆周间隙需要两个圆");
      const double d = length(y.center - x.center);
      r.measure = std::max({0., d - x.radius - y.radius, std::abs(x.radius - y.radius) - d});
      end = y.center;
      r.label = QStringLiteral("圆周最短间隙");
    }
  }

  if (!std::isfinite(r.measure)) fail("测量结果不是有限数值");
  r.values["value"] = r.measure;
  r.overlay.moveTo(start);
  r.overlay.lineTo(end);
  r.center = (start + end) / 2.;
  out.measureName = r.label + QStringLiteral(" / ") + r.unit;
  out.objects.append(r);
}

}  // namespace

bool acceptsData(Algorithm tool, const QString& type, bool second) {
  if (calibrationTool(tool))
    return !second &&
           type == (tool == Algorithm::StereoCalibration ? "MultiView" : "ImageSequence");
  if (tool == Algorithm::StereoRectify) return type == "Image" || (!second && type == "MultiView");
  if (tool == Algorithm::StructuredDecode) return !second && type == "ImageSequence";
  if (!dataTool(tool)) return false;
  if (tool == Algorithm::StructuredReconstruct) return !second && type == "Correspondence";
  if (tool == Algorithm::StructuredImage)
    return !second && (type == "Correspondence" || type == "PointCloud");
  if (tool == Algorithm::StereoDisparity) return !second && type == "StereoPair";
  if (tool == Algorithm::StereoReconstruct) return !second && type == "Disparity";
  if (tool == Algorithm::DisparityFilter) return !second && type == "Disparity";
  if (tool == Algorithm::StereoImage)
    return !second && (type == "StereoPair" || type == "Disparity" || type == "PointCloud");
  if (tool == Algorithm::CloudSelect) return second ? type == "Region" : type == "PointCloud";
  if (tool == Algorithm::CloudMeasure) return type == "PointCloud" || (second && type == "Plane3D");
  if (tool == Algorithm::SphereFit || tool == Algorithm::PlaneFit)
    return !second && type == "PointCloud";
  if (isContourOperator(tool)) return !second && type == "XLD";
  if (tool == Algorithm::RegionMorph || tool == Algorithm::RegionFilter ||
      tool == Algorithm::RegionFeatures || tool == Algorithm::RegionBoolean)
    return type == "Region" && (!second || tool == Algorithm::RegionBoolean);
  if (tool == Algorithm::PlaneMeasure)
    return type == "Point" || type == "Circle" || type == "Ellipse" || type == "Line" ||
           type == "Match";
  if (tool == Algorithm::ScaleCalibration) return !second && type == "Value";
  if (tool == Algorithm::Judge)
    return !second && (type == "Value" || type == "Plane3D" || type == "Circle" || type == "Line" ||
                       type == "Ellipse" || type == "Rectangle");
  return type == "Circle" || type == "Line" || type == "Match" || type == "Ellipse" ||
         type == "Point";
}

Result executeGeometry(const Document& stage, const NodeOutput* a, const NodeOutput* b) {
  const auto algorithm = stage.parameters.algorithm;
  if (spatialTool(algorithm)) return executeSpatial(stage, a, b);
  if (algorithm == Algorithm::PlaneMeasure) return executePlaneMeasure(stage, a, b);
  if (algorithm >= Algorithm::RegionMorph && algorithm <= Algorithm::ScaleCalibration)
    return executeDetection(stage, a, b);

  Result out;
  QElapsedTimer timer;
  timer.start();
  stage.parameters.validate();
  out.outputImage = stage.image;  // Raster is only a carrier; output remains typed geometry.
  out.pipeline = operatorDefinition(algorithm).name;

  if (isContourOperator(algorithm))
    executeContourTool(stage, a, out);
  else if (algorithm == Algorithm::Judge)
    executeJudgeTool(stage.parameters, a, out);
  else
    executeMeasureTool(stage.parameters, a, b, out);

  out.algorithmMs = out.totalMs = timer.nsecsElapsed() / 1e6;
  out.steps.append({out.pipeline, out.algorithmMs});
  return out;
}

}  // namespace workbench
