// Copyright 2026 MVKit contributors
// SPDX-License-Identifier: Apache-2.0
#include "io/document_json.hpp"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSaveFile>
#include <cmath>
#include <stdexcept>

#include "io/project_io.hpp"
#include "model/input_data.hpp"
#include "model/metadata_limits.hpp"
#include "operators/image_processing.hpp"
#include "operators/operator_registry.hpp"
#include "operators/spatial_operators.hpp"
#include "runtime/worker_protocol.hpp"

namespace workbench {
namespace {

[[noreturn]] void invalid(const QString& message) {
  throw std::runtime_error(message.toUtf8().constData());
}

double number(const QJsonObject& object, const char* key) {
  const auto value = object.value(QLatin1String(key));
  if (!value.isDouble() || !std::isfinite(value.toDouble()))
    invalid(QStringLiteral("工程参数无效：") + key);
  return value.toDouble();
}

int integer(const QJsonObject& object, const char* key) {
  const double value = number(object, key);
  if (value != std::floor(value) || value < 0 || value > 65535)
    invalid(QStringLiteral("工程整数参数无效：") + key);
  return static_cast<int>(value);
}

}  // namespace

QJsonObject nodeSettingsJson(const NodeSettings& s) {
  auto encode = [](const Roi& r) {
    return QJsonObject{{"kind", int(r.kind)},         {"x", r.bounds.x()},
                       {"y", r.bounds.y()},           {"width", r.bounds.width()},
                       {"height", r.bounds.height()}, {"angle", r.angle},
                       {"innerRatio", r.innerRatio}};
  };
  QJsonArray exclusions;
  for (const auto& r : s.exclusions)
    exclusions.append(encode(r));
  QJsonObject inputs;
  for (auto it = s.inputs.cbegin(); it != s.inputs.cend(); ++it)
    inputs[it.key()] = QJsonObject{{"node", it->node}, {"output", it->output}};
  QJsonObject result{
      {"scope", int(s.scope)},
      {"inputs", inputs},
      {"regionSource", s.regionSource},
      {"roi", encode(s.roi)},
      {"templateRoi", encode(s.templateRoi)},
      {"exclusions", exclusions},
      {"referenceSize", QJsonArray{s.referenceSize.width(), s.referenceSize.height()}},
      {"poseSource", s.poseSource},
      {"referenceX", s.referencePosition.x()},
      {"referenceY", s.referencePosition.y()},
      {"referenceAngle", s.referenceAngle},
      {"poseInstance", s.poseInstance},
      {"iteratePose", s.iteratePose},
      {"poseReferenceSet", s.poseReferenceSet},
      {"modelId", s.modelId},
      {"dataA", s.dataA},
      {"dataB", s.dataB},
      {"calibrationSource", s.calibrationSource},
      {"referencePixelKey", s.referencePixelKey},
      {"referenceModelKey", s.referenceModelKey}};
  if (s.referenceScale != 1) result["referenceScale"] = s.referenceScale;
  return result;
}

NodeSettings nodeSettingsFromJson(const QJsonObject& o) {
  auto decode = [](const QJsonObject& r) {
    const int kind = integer(r, "kind");
    if (kind > 4) invalid(QStringLiteral("节点 ROI 类型无效"));
    return Roi{static_cast<RoiKind>(kind),
               QRectF(number(r, "x"), number(r, "y"), number(r, "width"), number(r, "height")),
               r.value("angle").toDouble(0), r.value("innerRatio").toDouble(.5)};
  };
  const int mode = integer(o, "scope");
  const double source = number(o, "regionSource");
  if (mode > 2 || source != std::floor(source) || source < -2 || source > 31)
    invalid(QStringLiteral("节点处理范围无效"));
  NodeSettings s{static_cast<ScopeMode>(mode), decode(o["roi"].toObject()),
                 decode(o["templateRoi"].toObject()), int(source)};
  const auto inputs = o["inputs"].toObject();
  if (inputs.size() > 32) invalid(QStringLiteral("节点输入过多"));
  for (auto it = inputs.begin(); it != inputs.end(); ++it) {
    const auto ref = it->toObject();
    const auto node = ref["node"].toDouble(-3);
    if (node != std::floor(node) || node < -2 || node > 31 || ref["output"].toString().size() > 128)
      invalid(QStringLiteral("具名输入绑定无效"));
    s.inputs[it.key()] = {int(node), ref["output"].toString()};
  }
  for (auto key : {"dataA", "dataB", "calibrationSource"})
    if (o.contains(key)) {
      const auto v = number(o, key);
      if (v != std::floor(v) || v < -2 || v > 31) invalid(QStringLiteral("类型化输入索引无效"));
      (QString(key) == "dataA"   ? s.dataA
       : QString(key) == "dataB" ? s.dataB
                                 : s.calibrationSource) = int(v);
    }
  if (o.contains("referenceSize")) {
    const auto size = o["referenceSize"].toArray();
    if (size.size() != 2 || size[0].toInt(-2) < -1 || size[1].toInt(-2) < -1)
      invalid(QStringLiteral("参考图像规格无效"));
    s.referenceSize = QSize(size[0].toInt(), size[1].toInt());
    const double pose = number(o, "poseSource");
    if (pose != std::floor(pose) || pose < -2 || pose > 31) invalid(QStringLiteral("定位输入无效"));
    s.poseSource = int(pose);
    s.referencePosition = {number(o, "referenceX"), number(o, "referenceY")};
    s.referenceAngle = number(o, "referenceAngle");
    if (o.contains("referenceScale")) {
      s.referenceScale = number(o, "referenceScale");
      if (s.referenceScale <= 0) invalid(QStringLiteral("定位参考比例无效"));
    }
    s.iteratePose = o.value("iteratePose").toBool(false);
    s.poseInstance = integer(o, "poseInstance");
    if (s.poseInstance > 99) invalid(QStringLiteral("定位实例无效"));
    s.poseReferenceSet = o["poseReferenceSet"].toBool();
    s.modelId = o["modelId"].toString();
    s.referencePixelKey = o["referencePixelKey"].toString();
    s.referenceModelKey = o["referenceModelKey"].toString();
    if (s.modelId.size() > 128 || o["exclusions"].toArray().size() > 16)
      invalid(QStringLiteral("范围配置过多"));
    for (const auto& value : o["exclusions"].toArray())
      s.exclusions.append(decode(value.toObject()));
  }
  return s;
}

QJsonObject parametersJson(const Parameters& p, const QString& path) {
  QJsonObject calibrationAsset;
  if (!p.calibrationArtifact.isEmpty())
    calibrationAsset = saveProjectAsset(path, p.calibrationArtifact, ".mvcalib");
  return QJsonObject{
      {"algorithm", operatorDefinition(p.algorithm).key},
      {"options", p.options},
      {"calibrationName", p.calibrationName},
      {"calibrationConfig", calibrationConfigJson(p.calibrationConfig, path, true)},
      {"calibrationAsset", calibrationAsset},
      {"filter", p.filter},
      {"mask", p.mask},
      {"gray", p.gray},
      {"template", p.templatePath.isEmpty()
                       ? QString()
                       : QFileInfo(path).absoluteDir().relativeFilePath(p.templatePath)},
      {"score", p.score},
      {"matches", p.matches},
      {"angleStart", p.angleStart},
      {"angleExtent", p.angleExtent},
      {"minimum", p.minimum},
      {"maximum", p.maximum},
      {"opening", p.opening},
      {"minimumArea", p.minimumArea},
      {"sigma", p.sigma},
      {"edgeLow", p.edgeLow},
      {"edgeHigh", p.edgeHigh}};
}

Parameters parametersFromJson(const QJsonObject& values, const QString& path, bool draft) {
  Parameters parameters;
  const auto algorithm = values["algorithm"].toString();
  parameters.algorithm = algorithmFromKey(algorithm);
  if (values.contains("filter")) {
    parameters.filter = integer(values, "filter");
    parameters.mask = integer(values, "mask");
    parameters.gray = integer(values, "gray");
    parameters.score = number(values, "score");
    parameters.matches = integer(values, "matches");
    parameters.angleStart = number(values, "angleStart");
    parameters.angleExtent = number(values, "angleExtent");
    const auto model = values["template"].toString();
    if (!model.isEmpty()) parameters.templatePath = resolveProjectResource(path, model);
  }
  parameters.minimum = number(values, "minimum");
  parameters.maximum = number(values, "maximum");
  parameters.opening = number(values, "opening");
  parameters.minimumArea = number(values, "minimumArea");
  parameters.sigma = number(values, "sigma");
  parameters.edgeLow = integer(values, "edgeLow");
  parameters.edgeHigh = integer(values, "edgeHigh");
  const auto options = values.value("options");
  if (!options.isUndefined() && !options.isObject()) invalid(QStringLiteral("工具参数须为对象"));
  parameters.options = options.toObject();
  if (draft) parameters.validateOptions();
  parameters.calibrationName = values["calibrationName"].toString();
  parameters.calibrationConfig =
      calibrationConfigJson(values["calibrationConfig"].toObject(), path, false);
  const auto calibBytes = values["calibrationArtifact"].toString().toLatin1();
  if (calibBytes.size() > 12 * 1024 * 1024) invalid(QStringLiteral("标定资源过大"));
  parameters.calibrationArtifact = QByteArray::fromBase64(calibBytes);
  if (!values["calibrationAsset"].toObject().isEmpty()) {
    const auto asset = values["calibrationAsset"].toObject();
    QFile file(resolveProjectResource(path, asset["file"].toString()));
    if (!file.open(QIODevice::ReadOnly) || file.size() <= 0 || file.size() > 8 * 1024 * 1024)
      invalid(QStringLiteral("标定资源缺失或过大"));
    parameters.calibrationArtifact = file.readAll();
    if (QString::fromLatin1(
            QCryptographicHash::hash(parameters.calibrationArtifact, QCryptographicHash::Sha256)
                .toHex()) != asset["sha256"].toString())
      invalid(QStringLiteral("标定资源校验失败"));
  }
  if (!calibBytes.isEmpty() && parameters.calibrationArtifact.toBase64() != calibBytes)
    invalid(QStringLiteral("标定资源编码无效"));
  if (!draft) parameters.validate();
  return parameters;
}

QJsonObject projectJson(const Document& document, const QString& path, bool draft) {
  if (!document.hasImage()) invalid(QStringLiteral("请先打开图像"));
  if (!draft) document.parameters.validate();
  validateRoi(document.roi, document.preview.width(), document.preview.height());
  const auto& r = document.roi;
  return {{"sourceInputs", sourceInputsJson(document, path)},
          {"capture", captureJson(document, path)},
          {"format", "mvkit-workbench"},
          {"version", 1},
          {"image", QFileInfo(path).absoluteDir().relativeFilePath(document.imagePath)},
          {"parameters", parametersJson(document.parameters, path)},
          {"roi", QJsonObject{{"kind", r.kind == RoiKind::None               ? "none"
                                       : r.kind == RoiKind::Rectangle        ? "rectangle"
                                       : r.kind == RoiKind::RotatedRectangle ? "rotated_rectangle"
                                       : r.kind == RoiKind::Annulus          ? "annulus"
                                                                             : "circle"},
                              {"angle", r.angle},
                              {"innerRatio", r.innerRatio},
                              {"x", r.bounds.x()},
                              {"y", r.bounds.y()},
                              {"width", r.bounds.width()},
                              {"height", r.bounds.height()}}},
          {"rangeOverrides",
           [&] {
             QJsonArray a;
             for (bool v : document.rangeOverrides)
               a.append(v);
             return a;
           }()},
          {"workbenchRanges",
           [&] {
             QJsonArray a;
             for (const auto& s : document.workbenchRanges)
               a.append(nodeSettingsJson(s));
             return a;
           }()},
          {"workbenchOverrides",
           [&] {
             QJsonArray a;
             for (bool v : document.workbenchOverrides)
               a.append(v);
             return a;
           }()},
          {"nodeSettings", [&] {
             QJsonArray array;
             for (const auto& s : document.nodeSettings)
               array.append(nodeSettingsJson(s));
             return array;
           }()}};
}

void saveProject(const Document& document, const QString& path) {
  const auto bytes = QJsonDocument(projectJson(document, path)).toJson();
  QSaveFile file(path);
  if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit())
    invalid(file.errorString());
}

Document loadProject(const QString& path) {
  QFile file(path);
  if (!file.open(QIODevice::ReadOnly)) invalid(file.errorString());
  if (file.size() > metadataByteLimit) invalid(QStringLiteral("工程文件过大"));
  QJsonParseError error;
  const auto json = QJsonDocument::fromJson(file.readAll(), &error);
  if (error.error != QJsonParseError::NoError || !json.isObject())
    invalid(QStringLiteral("工程 JSON 无效：") + error.errorString());
  return documentFromJson(json.object(), path);
}

Document documentFromJson(const QJsonObject& root, const QString& path, bool draft,
                          const std::atomic_bool* cancelled) {
  if (root["format"] != "mvkit-workbench" || root["version"] != 1)
    invalid(QStringLiteral("不支持的工程格式或版本"));
  const auto imagePath = root["image"].toString();
  if (imagePath.isEmpty()) invalid(QStringLiteral("工程缺少图像路径"));
  const auto parameters = parametersFromJson(root["parameters"].toObject(), path, draft);
  const auto roiValues = root["roi"].toObject();
  const auto kind = roiValues["kind"].toString();
  if (kind != "none" && kind != "rectangle" && kind != "circle" && kind != "rotated_rectangle" &&
      kind != "annulus")
    invalid(QStringLiteral("工程 ROI 类型无效"));
  Roi roi{kind == "none"                ? RoiKind::None
          : kind == "rectangle"         ? RoiKind::Rectangle
          : kind == "rotated_rectangle" ? RoiKind::RotatedRectangle
          : kind == "annulus"           ? RoiKind::Annulus
                                        : RoiKind::Circle,
          QRectF(number(roiValues, "x"), number(roiValues, "y"), number(roiValues, "width"),
                 number(roiValues, "height")),
          roiValues.value("angle").toDouble(0), roiValues.value("innerRatio").toDouble(.5)};
  if (cancelled && cancelled->load()) return {};
  auto document = loadImage(resolveProjectResource(path, imagePath));
  validateRoi(roi, document.preview.width(), document.preview.height());
  readSourceInputs(document, root["sourceInputs"].toObject(), path, cancelled);
  if (cancelled && cancelled->load()) return {};
  document.parameters = parameters;
  document.roi = roi;
  for (const auto& v : root["rangeOverrides"].toArray()) {
    if (!v.isBool()) invalid(QStringLiteral("范围覆盖标识无效"));
    document.rangeOverrides.append(v.toBool());
  }
  for (const auto& v : root["workbenchOverrides"].toArray()) {
    if (!v.isBool()) invalid(QStringLiteral("范围覆盖标识无效"));
    document.workbenchOverrides.append(v.toBool());
  }
  for (const auto& v : root["workbenchRanges"].toArray())
    document.workbenchRanges.append(nodeSettingsFromJson(v.toObject()));
  if (document.rangeOverrides.size() > 32 || document.workbenchOverrides.size() > toolSlotCount ||
      document.workbenchRanges.size() > toolSlotCount)
    invalid(QStringLiteral("范围覆盖数量无效"));
  if (root.contains("nodeSettings")) {
    if (!root["nodeSettings"].isArray() || root["nodeSettings"].toArray().size() > 32)
      invalid(QStringLiteral("节点范围数量无效"));
    for (const auto& value : root["nodeSettings"].toArray()) {
      if (!value.isObject()) invalid(QStringLiteral("节点范围无效"));
      document.nodeSettings.append(nodeSettingsFromJson(value.toObject()));
    }
  }
  restoreCapture(document, root["capture"].toObject(), path, cancelled);
  return document;
}

}  // namespace workbench
