// Copyright 2026 MVKit contributors
// SPDX-License-Identifier: Apache-2.0
#include "operators/range_model.hpp"
#include "io/project_io.hpp"

#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QTransform>
#include <algorithm>
#include <cmath>
#include <stdexcept>

#include "model/image_preview.hpp"
#include "runtime/worker_protocol.hpp"

#include "model/workflow_ports.hpp"
#include "io/document_json.hpp"

namespace workbench {
namespace {
constexpr double radians = 3.14159265358979323846 / 180.;

void require(bool ok, const char* text) {
  if (!ok) throw std::runtime_error(text);
}

bool validScaleRange(double minimum, double maximum) {
  return std::isfinite(minimum) && std::isfinite(maximum) && minimum > 0 && maximum >= minimum;
}

void validateTrainingScale(const ModelResource& m) {
  if (m.scaled)
    require(m.algorithm == Algorithm::ShapeMatch && validScaleRange(m.scaleMin, m.scaleMax) &&
                (m.scaleMin != 1 || m.scaleMax != 1),
            "轮廓模板的训练比例无效");
}

QString digest(const QByteArray& bytes) {
  return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}

QByteArray readFile(const QString& path) {
  QFile f(path);
  require(f.open(QIODevice::ReadOnly) && f.size() <= 128LL * 1024 * 1024,
          "无法读取模型资源，或资源过大");
  return f.readAll();
}

QByteArray serializeModelArtifact(const mv::MvHandle& model) {
  const auto item = model.SerializeHandle();
  std::int64_t size = 0;
  const auto* bytes = static_cast<const char*>(item.GetSerializedItemPtr(&size));
  require(size > 0 && size <= 128LL * 1024 * 1024, "模型资源过大或为空");
  return QByteArray(bytes, int(size));
}

mv::MvHandle cachedModelArtifact(const QByteArray& artifact) {
  // Matching uses read-only handles. Keep one small model per executing thread
  // so multiple matches can reuse its SDK search cache within a worker task.
  constexpr int maxCachedArtifact = 1024 * 1024;

  struct CacheEntry {
    QByteArray bytes;
    mv::MvHandle model;
  };

  thread_local CacheEntry cached;
  if (!artifact.isEmpty() && cached.bytes == artifact) return cached.model;
  auto model = deserializeModelArtifact(artifact);
  if (artifact.size() <= maxCachedArtifact) cached = {artifact, model};
  return model;
}
}  // namespace

mv::MvHandle deserializeModelArtifact(const QByteArray& artifact) {
  require(!artifact.isEmpty() && artifact.size() <= 128LL * 1024 * 1024, "模型资源过大或为空");
  mv::MvHandle native;
  native.DeserializeHandle(
      mv::MvSerializedItem(const_cast<char*>(artifact.constData()), artifact.size(), "true"));
  return native;
}

QString referenceImageKey(const mv::MvImage& image) {
  return digest(encodeImage(image));
}

const ModelResource* findModel(const QVector<ModelResource>& models, const QString& id) {
  for (const auto& m : models)
    if (m.id == id) return &m;
  return nullptr;
}

QJsonObject modelSettingsJson(const ModelResource& m) {
  NodeSettings s;
  s.roi = m.trainingRoi;
  s.exclusions = m.exclusions;
  QJsonObject result{{"id", m.id},
                     {"name", m.name},
                     {"algorithm", int(m.algorithm)},
                     {"referencePath", m.referencePath},
                     {"artifactOnly", m.artifactOnly},
                     {"independent", m.independent},
                     {"training", nodeSettingsJson(s)},
                     {"angleStart", m.angleStart},
                     {"angleExtent", m.angleExtent},
                     {"artifactKey", m.artifactKey},
                     {"originX", m.origin.x()},
                     {"originY", m.origin.y()},
                     {"buildMs", m.buildMs},
                     {"generation", m.generation}};
  if (m.scaled) {
    result["scaleMin"] = m.scaleMin;
    result["scaleMax"] = m.scaleMax;
  }
  return result;
}

ModelResource modelSettingsFromJson(const QJsonObject& o) {
  ModelResource m;
  m.id = o["id"].toString();
  m.name = o["name"].toString();
  m.referencePath = o["referencePath"].toString();
  m.artifactOnly = o["artifactOnly"].toBool(false);
  m.independent = o["independent"].toBool(false);
  const int a = o["algorithm"].toInt(-1);
  require(!m.id.isEmpty() && m.id.size() <= 128 && m.name.size() <= 256 &&
              (a == int(Algorithm::ShapeMatch) || a == int(Algorithm::NccMatch)),
          "模板类型或标识无效");
  m.algorithm = static_cast<Algorithm>(a);
  const auto s = nodeSettingsFromJson(o["training"].toObject());
  m.trainingRoi = s.roi;
  m.exclusions = s.exclusions;
  m.angleStart = o["angleStart"].toDouble(NAN);
  m.angleExtent = o["angleExtent"].toDouble(NAN);
  require(std::isfinite(m.angleStart) && std::isfinite(m.angleExtent) && m.angleStart >= -180 &&
              m.angleStart <= 180 && m.angleExtent >= 0 && m.angleExtent <= 360,
          "模型训练角度无效");
  m.scaled = o.contains("scaleMin") || o.contains("scaleMax");
  if (m.scaled) {
    m.scaleMin = o["scaleMin"].toDouble(NAN);
    m.scaleMax = o["scaleMax"].toDouble(NAN);
    validateTrainingScale(m);
  }
  m.artifactKey = o["artifactKey"].toString();
  m.origin = {o["originX"].toDouble(), o["originY"].toDouble()};
  m.buildMs = o["buildMs"].toDouble();
  m.generation = o["generation"].toInt(0);
  require(m.generation >= 0, "模型训练版本无效");
  return m;
}

QString modelBuildKey(const ModelResource& m) {
  if (m.artifactOnly)
    return QStringLiteral("native-%1:").arg(int(m.algorithm)) + digest(m.artifact);
  auto o = modelSettingsJson(m);
  for (const char* key : {"id", "name", "referencePath", "artifactKey", "originX", "originY",
                          "buildMs", "generation", "artifactOnly", "independent"})
    o.remove(key);
  // Preserve the 0.2.0 training fingerprint. Processing iteration and
  // inactive ROI parameters do not contribute to training.
  auto training = o["training"].toObject();
  training.remove("iteratePose");
  auto canonical = [](QJsonObject roi) {
    const int kind = roi["kind"].toInt();
    if (kind != int(RoiKind::RotatedRectangle)) roi.remove("angle");
    if (kind != int(RoiKind::Annulus)) roi.remove("innerRatio");
    return roi;
  };
  for (const auto* key : {"roi", "templateRoi"})
    training[key] = canonical(training[key].toObject());
  QJsonArray exclusions;
  for (const auto& value : training["exclusions"].toArray())
    exclusions.append(canonical(value.toObject()));
  training["exclusions"] = exclusions;
  o["training"] = training;
  o["pixels"] = referenceImageKey(m.referenceImage);
  return digest(QJsonDocument(o).toJson(QJsonDocument::Compact));
}

mv::MvRegion trainingDomain(const ModelResource& m) {
  require(m.referenceImage.CountObj() == 1, "请设置模板参考图像");
  require(m.trainingRoi.kind != RoiKind::None, "请绘制训练范围");
  validateRoi(m.trainingRoi, int(m.referenceImage.Width()), int(m.referenceImage.Height()));
  auto domain = m.referenceImage.GetDomain().Intersection(makeRegion(m.trainingRoi));
  for (const auto& r : m.exclusions)
    if (r.kind != RoiKind::None) {
      validateRoi(r, int(m.referenceImage.Width()), int(m.referenceImage.Height()));
      domain = domain.Difference(makeRegion(r));
    }
  return domain;
}

void buildModel(ModelResource& m) {
  require(!m.artifactOnly, "此模板不含训练参考，请先设置参考图像");
  validateTrainingScale(m);
  auto domain = trainingDomain(m);
  mv::MvTuple row, col;
  const auto area = domain.AreaCenter(&row, &col);
  require(area.Length() == 1 && area.D() > 0, "训练范围没有有效像素");
  const QPointF origin(col.D(), row.D());
  auto pattern = m.referenceImage.ReduceDomain(domain);
  if (pattern.Channels() == 3) pattern = pattern.Rgb1ToGray();
  QByteArray artifact;
  QElapsedTimer timer;
  timer.start();
  if (m.algorithm == Algorithm::ShapeMatch) {
    const auto model =
        m.scaled ? pattern.CreateScaledShapeModel(1, m.angleStart * radians,
                                                  m.angleExtent * radians, .05, m.scaleMin,
                                                  m.scaleMax, 0., "none", "use_polarity", 30, 10)
                 : pattern.CreateShapeModel(1, m.angleStart * radians, m.angleExtent * radians, .05,
                                            "none", "use_polarity", 30, 10);
    artifact = serializeModelArtifact(model);
  } else {
    const auto model = pattern.CreateNccModel(1, m.angleStart * radians, m.angleExtent * radians,
                                              .05, "use_polarity");
    artifact = serializeModelArtifact(model);
  }
  const double buildMs = timer.nsecsElapsed() / 1e6;
  const auto key = modelBuildKey(m);
  QTransform offset;
  offset.translate(-origin.x(), -origin.y());
  const auto outline = offset.map(imageDomainPath(pattern));
  m.origin = origin;
  m.artifact = std::move(artifact);
  m.artifactKey = key;
  m.outline = outline;
  m.buildMs = buildMs;
  ++m.generation;
}

Result findWithModel(const Document& d, ModelResource& m) {
  require(m.algorithm == d.parameters.algorithm, "所选模型与算子类型不匹配");
  validateTrainingScale(m);
  const auto& p = d.parameters;
  double minimum = m.scaleMin, maximum = m.scaleMax;
  if (const auto range = p.shapeSearchScale(); m.scaled && range) {
    minimum = std::max(range->first, m.scaleMin);
    maximum = std::min(range->second, m.scaleMax);
    require(minimum <= maximum, "查找比例与训练范围没有交集");
  }
  if (m.artifactOnly)
    require(!m.artifact.isEmpty() && m.artifactKey == modelBuildKey(m),
            "模板文件未就绪，请重新加载");
  else if (m.artifact.isEmpty() || m.artifactKey != modelBuildKey(m))
    buildModel(m);
  if (m.outline.isEmpty() && !m.artifactOnly) {
    QTransform offset;
    offset.translate(-m.origin.x(), -m.origin.y());
    m.outline = offset.map(imageDomainPath(m.referenceImage.ReduceDomain(trainingDomain(m))));
  }
  const auto native = cachedModelArtifact(m.artifact);
  auto input = d.image;
  if (input.Channels() == 3) input = input.Rgb1ToGray();
  mv::MvTuple rows, columns, angles, scales, scores;
  QElapsedTimer timer;
  if (m.algorithm == Algorithm::ShapeMatch) {
    const mv::MvShapeModel model(native);
    if (m.artifactOnly && m.outline.isEmpty()) {
      const auto contours = model.GetShapeModelContours(1);
      for (std::int64_t i = 1; i <= contours.CountObj(); ++i) {
        mv::MvTuple contourRows, contourColumns;
        contours.SelectObj(i).GetContourXld(&contourRows, &contourColumns);
        for (std::size_t j = 0; j < contourRows.Length(); ++j) {
          const QPointF point(contourColumns.D(j), contourRows.D(j));
          if (j == 0)
            m.outline.moveTo(point);
          else
            m.outline.lineTo(point);
        }
      }
    }
    timer.start();
    if (m.scaled)
      input.FindScaledShapeModel(model, p.angleStart * radians, p.angleExtent * radians, minimum,
                                 maximum, p.score, p.matches, .5, "least_squares", 1, .9, &rows,
                                 &columns, &angles, &scales, &scores);
    else
      input.FindShapeModel(model, p.angleStart * radians, p.angleExtent * radians, p.score,
                           p.matches, .5, "least_squares", 1, .9, &rows, &columns, &angles,
                           &scores);
  } else {
    const mv::MvNCCModel model(native);
    timer.start();
    input.FindNccModel(model, p.angleStart * radians, p.angleExtent * radians, p.score, p.matches,
                       .5, "true", 1, &rows, &columns, &angles, &scores);
  }
  Result r;
  r.algorithmMs = timer.nsecsElapsed() / 1e6;
  for (std::size_t i = 0; i < rows.Length(); ++i) {
    ResultObject o;
    o.type = "Match";
    o.center = {columns.D(i), rows.D(i)};
    const double angle = angles.D(i);
    const double scale = m.scaled ? scales.D(i) : 1.;
    require(std::isfinite(scale) && scale > 0, "轮廓匹配返回了无效的比例");
    if (m.algorithm == Algorithm::ShapeMatch) {
      // Undo the SDK's pixel-corner affine correction for the Qt pixel center.
      const double cosine = std::cos(angle), sine = std::sin(angle);
      o.center += QPointF(.5 * (scale * (cosine + sine) - 1), .5 * (scale * (cosine - sine) - 1));
    }
    o.angle = -angle / radians;  // SDK CCW -> Qt image clockwise
    o.values["sdkAngle"] = angle / radians;
    o.values["angle"] = o.angle;
    o.values["scale"] = scale;
    o.measure = scores.D(i);
    QTransform pose;
    pose.translate(o.center.x(), o.center.y());
    pose.rotate(o.angle);
    pose.scale(scale, scale);
    o.overlay = pose.map(m.outline);
    if (o.overlay.isEmpty()) {
      QPainterPath cross;
      cross.moveTo(-7, 0);
      cross.lineTo(7, 0);
      cross.moveTo(0, -7);
      cross.lineTo(0, 7);
      o.overlay = pose.map(cross);
    }
    r.objects.append(o);
  }
  r.pipeline = m.algorithm == Algorithm::ShapeMatch ? QStringLiteral("轮廓匹配")
                                                    : QStringLiteral("灰度匹配");
  r.measureName = QStringLiteral("匹配得分");
  r.steps.append({r.pipeline, r.algorithmMs});
  return r;
}

mv::MvRegion resolveRange(const Document& root, int node, const NodeSettings& s,
                          const mv::MvImage& image, const QVector<NodeOutput>& outputs) {
  const QSize size(int(image.Width()), int(image.Height()));
  if (s.referenceSize.isValid() && s.referenceSize != size &&
      (s.scope == ScopeMode::Manual || !s.exclusions.isEmpty()))
    throw std::runtime_error("图像规格与节点范围不一致，请启用此图覆盖；不会自动缩放 ROI");
  auto domain = image.GetDomain();
  mv::MvHomMat2D pose;
  const bool follow = s.poseSource != -1;
  if (follow) {
    require(node >= 0 && workflowObjectSources(root, node, "Match").contains(s.poseSource),
            "定位输入未连接或类型不匹配");
    require(s.poseReferenceSet, "请设置定位参考位置");
    const auto& output = outputs[s.poseSource];
    require(s.referenceModelKey.isEmpty() || s.referenceModelKey == output.modelKey,
            "定位模型已变化，请重新设置参考位置");
    require(output.state == NodeState::Success && s.poseInstance < output.objects.size(),
            "定位未找到所选实例，当前节点不执行");
    const auto& match = output.objects[s.poseInstance];
    require(match.type == "Match", "定位结果类型无效");
    require(output.coordinateFrame == root.coordinateFrame, "定位与输入图像坐标系不一致");
    // Matcher/Qt poses use (Column,Row) pixel centers. AffineTransRegion's
    // public matrix uses (Row,Column) pixel corners: exchange the rotation
    // orientation and conjugate by the half-pixel translation.
    pose.VectorAngleToRigid(s.referencePosition.y() + .5, s.referencePosition.x() + .5,
                            -s.referenceAngle * radians, match.center.y() + .5,
                            match.center.x() + .5, -match.angle * radians);
    const double scale = match.values.value("scale", 1.) / s.referenceScale;
    require(std::isfinite(scale) && scale > 0, "定位跟随比例无效");
    if (scale != 1.)
      pose = pose.HomMat2dScale(scale, scale, match.center.y() + .5, match.center.x() + .5);
  }
  auto geometry = [&](const Roi& r) {
    require(r.kind != RoiKind::None, "请绘制当前范围");
    validateRoi(r, s.referenceSize.isValid() ? s.referenceSize.width() : size.width(),
                s.referenceSize.isValid() ? s.referenceSize.height() : size.height());
    auto region = makeRegion(r);
    return follow ? region.AffineTransRegion(pose, "nearest_neighbor") : region;
  };
  if (s.scope == ScopeMode::Manual)
    domain = domain.Intersection(geometry(s.roi));
  else if (s.scope == ScopeMode::Region) {
    require(node >= 0 && workflowObjectSources(root, node, "Region").contains(s.regionSource),
            "区域输入未连接或类型不匹配");
    require(outputs[s.regionSource].coordinateFrame == root.coordinateFrame,
            "区域与图像坐标系不一致");
    domain = domain.Intersection(regionMask(outputs[s.regionSource].regions));
  }
  for (const auto& r : s.exclusions)
    if (r.kind != RoiKind::None) domain = domain.Difference(geometry(r));
  return domain;
}

QJsonArray saveModels(const QVector<ModelResource>& models, const QString& projectPath) {
  QJsonArray result;
  for (const auto& m : models) {
    auto o = modelSettingsJson(m);
    if (QFileInfo(m.referencePath).isAbsolute())
      o["referencePath"] = QFileInfo(projectPath).absoluteDir().relativeFilePath(m.referencePath);
    if (m.referenceImage.CountObj())
      o["reference"] = saveProjectAsset(projectPath, encodeImage(m.referenceImage), ".mvimage");
    if (!m.artifact.isEmpty() && m.artifactKey == modelBuildKey(m))
      o["artifact"] = saveProjectAsset(projectPath, m.artifact, ".mvmodel");
    result.append(o);
  }
  return result;
}

QVector<ModelResource> loadModels(const QJsonArray& array, const QString& projectPath,
                                  const std::atomic_bool* cancelled) {
  require(array.size() <= 1024, "工程模型过多");
  QVector<ModelResource> result;
  auto asset = [&](const QJsonObject& o) {
    const auto bytes = readFile(resolveProjectResource(projectPath, o["file"].toString()));
    require(digest(bytes) == o["sha256"].toString(), "模型资源校验失败");
    return bytes;
  };
  for (const auto& value : array) {
    if (cancelled && cancelled->load()) return {};
    auto o = value.toObject();
    auto m = modelSettingsFromJson(o);
    require(!findModel(result, m.id), "模型标识重复");
    if (o.contains("reference")) {
      m.referenceImage = decodeImage(asset(o["reference"].toObject()));
      m.preview = makePreview(m.referenceImage).image;
    }
    if (o.contains("artifact")) m.artifact = asset(o["artifact"].toObject());
    if (!m.artifact.isEmpty() && m.artifactKey != modelBuildKey(m)) m.artifact.clear();
    result.append(m);
  }
  return result;
}
}  // namespace workbench
