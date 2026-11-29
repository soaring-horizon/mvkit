// Copyright 2026 MVKit contributors
// SPDX-License-Identifier: Apache-2.0
#include "model/workflow_ports.hpp"
#include "model/spatial_data.hpp"
#include "runtime/execution.hpp"
#include "operators/operator_registry.hpp"
#include <QJsonArray>
#include <algorithm>
#include <stdexcept>

namespace workbench {
QString outputSummary(const Parameters& p) {
  const auto ports = outputPorts(p);
  return ports.size() == 1 ? ports.first().type : QStringLiteral("%1 项输出").arg(ports.size());
}

QVector<OutputPort> outputPorts(const Parameters& p) {
  QVector<OutputPort> ports;
  auto add = [&](const char* key, const QString& label, const char* type = "Image") {
    ports.append({QString::fromLatin1(key), label, QString::fromLatin1(type)});
  };
  const auto a = p.algorithm;
  if (a == Algorithm::StereoRectify) {
    add("left", QStringLiteral("校正左图"));
    add("right", QStringLiteral("校正右图"));
    add("geometry", QStringLiteral("校正几何模型"), "StereoGeometry");
  } else if (a == Algorithm::StereoDisparity || a == Algorithm::DisparityFilter) {
    add("disparity", QStringLiteral("视差图"));
    add("score", QStringLiteral("匹配代价"));
    add("domain", QStringLiteral("有效域"), "Region");
    if (a == Algorithm::DisparityFilter) {
      add("disparityValid", QStringLiteral("有效视差图"));
      add("rejection", QStringLiteral("过滤原因图"));
      add("result", QStringLiteral("过滤统计"), "Value");
    }
  } else if (a == Algorithm::StructuredDecode) {
    add("result", QStringLiteral("投影对应关系"), "Correspondence");
    add("reference", QStringLiteral("参考图像"));
    add("projectorColumn", QStringLiteral("投影仪列坐标"));
    add("projectorRow", QStringLiteral("投影仪行坐标"));
    add("contrast", QStringLiteral("调制度"));
    add("confidence", QStringLiteral("归一化调制度"));
    add("decodeValid", QStringLiteral("解码有效图"));
    add("decodeReason", QStringLiteral("解码原因图"));
    add("domain", QStringLiteral("有效域"), "Region");
  } else if (multiViewInput(p)) {
    // Multi-view acquisition remains a resource container for calibration;
    // ordinary algorithms can bind its individual images directly.
    add("result", QStringLiteral("多视数据"), "MultiView");
    auto views = p.options["viewRoles"].toArray();
    if (views.isEmpty()) views = {"left", "right"};
    for (const auto& view : views) {
      const auto key = view.toString();
      ports.append({key == "left" || key == "right" ? key : "view:" + key,
                    key == "left"    ? QStringLiteral("左目图像")
                    : key == "right" ? QStringLiteral("右目图像")
                                     : key,
                    "Image"});
    }
  } else {
    const auto type = outputType(p);
    ports.append({type == "Image" ? "image" : "result",
                  operatorDefinition(a).name + QStringLiteral("结果"), type});
    if (type == "PointCloud" || a == Algorithm::SphereFit || a == Algorithm::PlaneFit) {
      add("x", QStringLiteral("X 坐标图"));
      add("y", QStringLiteral("Y 坐标图"));
      add("depth", QStringLiteral("深度 Z 图"));
      add("domain", QStringLiteral("有效域"), "Region");
    }
    if (a == Algorithm::SphereFit || a == Algorithm::PlaneFit)
      add("fitResidual", QStringLiteral("拟合残差图"));
    if (a == Algorithm::StereoReconstruct || a == Algorithm::StructuredReconstruct)
      add("valid", QStringLiteral("有效三维点图"));
  }
  // Numerical fields are outputs, not preview components. The schema follows
  // the current algorithm options (e.g. plane/sphere metrics).
  const auto numeric = numericalOutputSchema(p);
  for (auto it = numeric.values.cbegin(); it != numeric.values.cend(); ++it)
    ports.append({"value:" + it.key(), fieldLabel(it.key()), "Value"});
  if (a == Algorithm::ShapeMatch || a == Algorithm::NccMatch) {
    add("value:score", QStringLiteral("匹配得分"), "Value");
    add("value:angle", QStringLiteral("角度"), "Value");
  }
  return ports;
}

QVector<InputPort> inputPorts(const Parameters& p) {
  QVector<InputPort> ports;
  const auto a = p.algorithm;
  if (sourceTool(a)) return ports;
  if (a == Algorithm::StereoRectify || a == Algorithm::StereoDisparity) {
    ports = {{"ObjectA", QStringLiteral("左图像"), {"Image"}},
             {"ObjectB", QStringLiteral("右图像"), {"Image"}}};
  } else if (a == Algorithm::DisparityFilter) {
    ports = {{"ObjectA", QStringLiteral("视差图"), {"Image"}},
             {"ObjectB", QStringLiteral("匹配代价"), {"Image"}}};
  } else if (a == Algorithm::StereoReconstruct) {
    ports = {{"ObjectA", QStringLiteral("视差图"), {"Image"}},
             {"ObjectB", QStringLiteral("校正几何模型"), {"StereoGeometry"}}};
  } else if (typedInputTool(a)) {
    const QStringList types{
        "Image",   "MultiView",  "ImageSequence",  "Region",      "XLD",        "Point",
        "Circle",  "Ellipse",    "Rectangle",      "Line",        "Match",      "Value",
        "Plane3D", "PointCloud", "Correspondence", "Calibration", "StereoPair", "Disparity"};
    for (bool second : {false, true}) {
      if (second && !needsSecondInput(p) && a != Algorithm::CloudSelect) continue;
      QStringList accepted;
      for (const auto& type : types)
        if (acceptsData(a, type, second)) accepted << type;
      ports.append({second ? "ObjectB" : "ObjectA",
                    second ? QStringLiteral("输入 B") : QStringLiteral("输入"), accepted,
                    !second || needsSecondInput(p)});
    }
  } else
    ports.append({"Image", QStringLiteral("图像"), {"Image"}});
  if (calibrationConsumer(a))
    ports.append({"Calibration", QStringLiteral("标定模型"), {"Calibration"}, false});
  if (!captureTool(a) && !calibrationTool(a)) {
    ports.append({"Region", QStringLiteral("处理区域"), {"Region"}, false});
    ports.append({"Match", QStringLiteral("匹配定位"), {"Match"}, false});
  }
  return ports;
}

QVector<OutputPort> compatibleOutputs(const Parameters& source, const Parameters& target,
                                      const QString& slot) {
  QVector<OutputPort> result;
  for (const auto& in : inputPorts(target))
    if (in.key == slot)
      for (const auto& out : outputPorts(source))
        if (in.types.contains(out.type) &&
            (slot != "Calibration" || calibrationLink(source.algorithm, target.algorithm)))
          result.append(out);
  return result;
}

OutputBinding inputBinding(const NodeSettings& s, const QString& slot) {
  if (s.inputs.contains(slot)) return s.inputs[slot];
  return {slot == "ObjectA"       ? s.dataA
          : slot == "ObjectB"     ? s.dataB
          : slot == "Region"      ? s.regionSource
          : slot == "Match"       ? s.poseSource
          : slot == "Calibration" ? s.calibrationSource
                                  : -2,
          {}};
}

void setInputBinding(NodeSettings& s, const QString& slot, OutputBinding ref) {
  s.inputs[slot] = ref;
  if (slot == "ObjectA") s.dataA = ref.node;
  if (slot == "ObjectB") s.dataB = ref.node;
  if (slot == "Region") s.regionSource = ref.node;
  if (slot == "Match") s.poseSource = ref.node;
  if (slot == "Calibration") s.calibrationSource = ref.node;
}

void remapInputBindings(NodeSettings& s, const std::function<int(int)>& remap) {
  for (auto& ref : s.inputs)
    if (ref.node >= 0) ref.node = remap(ref.node);
}

NodeOutput selectOutput(const NodeOutput& source, const QString& key) {
  auto out = source;
  if (!out.outputImage.CountObj()) {
    out.outputImage = source.inputImage;
    out.preview = source.inputPreview;
  }
  if (key.isEmpty() || key == "result" || key == "image") {
    return out;
  }
  const auto viewKey = key.startsWith("view:") ? key.mid(5) : key;
  if (source.sourceData && source.sourceData->views.contains(viewKey)) {
    const auto& data = *source.sourceData;
    const int view = data.views.indexOf(viewKey);
    out.inputImage = out.outputImage = data.frames[view];
    out.inputPreview = out.preview = makePreview(out.outputImage).image;
    out.coordinateFrame = data.paths[view];
    out.effectiveDomain = out.outputImage.GetDomain();
    return out;
  }
  if (key.startsWith("value:")) {
    const auto field = key.mid(6);
    for (auto& object : out.objects) {
      if (field == "score" && object.type == "Match") object.values["score"] = object.measure;
      if (!object.values.contains(field))
        throw std::runtime_error("所选数值输出不存在，请重新选择输入");
      object.measure = object.values[field];
      object.unit = fieldUnit(object, field);
      object.type = "Value";
      object.label = fieldLabel(field);
      object.values = {{"value", object.measure}};
    }
    return out;
  }
  if (!source.spatial) throw std::runtime_error("所选输出不存在，请检查上游模式和输入绑定");
  if (key == "geometry") {
    if (source.spatial->calibration.isEmpty()) throw std::runtime_error("校正几何模型不存在");
    return out;
  }
  auto rasterKey = key == "domain" ? source.spatial->primary : key;
  if (!source.spatial->rasters.contains(rasterKey))
    throw std::runtime_error("所选图像输出不存在，请重新选择输入");
  const auto& raster = source.spatial->rasters[rasterKey];
  out.outputImage = raster.image;
  out.inputImage = raster.image;
  out.preview = out.inputPreview = makePreview(raster.image).image;
  out.coordinateFrame = raster.frame;
  out.effectiveDomain = raster.image.GetDomain();
  out.objects.clear();
  out.contours = {};
  out.regions = {};
  if (key == "domain") out.regions = out.effectiveDomain;
  return out;
}

namespace {
[[noreturn]] void invalidGraph(const QString& message) {
  throw std::runtime_error(message.toUtf8().constData());
}
}  // namespace

QVector<int> workflowSources(WorkflowGraphView graph) {
  if (!graph.inputs.isEmpty()) {
    if (graph.inputs.size() != graph.workflow.size())
      invalidGraph(QStringLiteral("节点输入数量无效"));
    auto sources = graph.inputs;
    if (!graph.links.isEmpty()) {
      for (int i = 0; i < sources.size(); ++i) {
        if (sources[i] != NodeIndex::Unconnected) continue;
        QVector<int> candidates;
        for (int source : workflowAncestors(graph.links, i))
          if (source == NodeIndex::PrimarySource ||
              (source >= 0 && source < graph.workflow.size() &&
               outputType(graph.workflow[source]) == "Image"))
            candidates.append(source);
        if (candidates.size() == 1) sources[i] = candidates.first();
      }
    }
    return sources;
  }
  QVector<int> sources;
  for (int i = 0; i < graph.workflow.size(); ++i)
    sources.append(i - 1);
  return sources;
}

QVector<QVector<int>> workflowConnections(WorkflowGraphView graph) {
  if (!graph.links.isEmpty()) {
    if (graph.links.size() != graph.workflow.size())
      invalidGraph(QStringLiteral("节点连线数量无效"));
    return graph.links;
  }
  QVector<QVector<int>> links;
  for (int source : workflowSources(graph))
    links.append(source >= NodeIndex::PrimarySource ? QVector<int>{source} : QVector<int>{});
  return links;
}

QVector<int> workflowAncestors(const QVector<QVector<int>>& links, int target) {
  QVector<int> found;
  QVector<bool> seen(links.size(), false);
  std::function<void(int)> visit = [&](int node) {
    if (node < 0 || node >= links.size() || seen[node]) return;
    seen[node] = true;
    for (int source : links[node]) {
      if (source < NodeIndex::PrimarySource || source >= links.size()) continue;
      if (!found.contains(source)) found.append(source);
      if (source >= 0) visit(source);
    }
  };
  visit(target);
  std::sort(found.begin(), found.end());
  return found;
}

QVector<int> workflowInputSources(const QVector<QVector<int>>& links, int target) {
  return workflowAncestors(links, target);
}

QVector<int> workflowImageSources(WorkflowGraphView graph, int target) {
  auto sources = workflowInputSources(workflowConnections(graph), target);
  sources.erase(std::remove_if(sources.begin(), sources.end(),
                               [&](int source) {
                                 if (source < 0) return false;
                                 const auto ports = outputPorts(graph.workflow[source]);
                                 return std::none_of(ports.begin(), ports.end(),
                                                     [](const OutputPort& p) {
                                                       return p.type == "Image";
                                                     });
                               }),
                sources.end());
  return sources;
}

QVector<int> workflowObjectSources(WorkflowGraphView graph, int target, const QString& type) {
  auto sources = workflowAncestors(workflowConnections(graph), target);
  sources.erase(std::remove_if(sources.begin(), sources.end(),
                               [&](int i) {
                                 if (i < 0) return true;
                                 const auto ports = outputPorts(graph.workflow[i]);
                                 return std::none_of(ports.begin(), ports.end(),
                                                     [&](const OutputPort& p) {
                                                       return p.type == type;
                                                     });
                               }),
                sources.end());
  return sources;
}

QVector<int> workflowOrder(WorkflowGraphView graph, bool allowDraft) {
  const auto sources = workflowSources(graph);
  const auto links = workflowConnections(graph);
  QVector<int> order, state(graph.workflow.size(), 0);
  std::function<void(int)> visit = [&](int i) {
    if (state[i] == 2) return;
    if (state[i] == 1) invalidGraph(QStringLiteral("连线不能形成循环"));
    state[i] = 1;
    for (int dependency : links[i]) {
      if (dependency < NodeIndex::PrimarySource || dependency >= graph.workflow.size() ||
          dependency == i)
        invalidGraph(QStringLiteral("节点连线无效"));
      if (dependency >= 0) visit(dependency);
    }
    const int source = sources[i];
    if (!allowDraft && !sourceTool(graph.workflow[i].algorithm) &&
        !captureTool(graph.workflow[i].algorithm) &&
        (source < NodeIndex::PrimarySource || !workflowImageSources(graph, i).contains(source)))
      invalidGraph(QStringLiteral("节点 %1 未连接有效图像输入").arg(i + 1));
    state[i] = 2;
    order.append(i);
  };
  for (int i = 0; i < graph.workflow.size(); ++i)
    visit(i);
  return order;
}

NodeSettings workflowNodeSettings(const Document& d, int node) {
  auto resolved = [&](NodeSettings s) {
    if (!typedInputTool(d.workflow[node].algorithm) && !sourceTool(d.workflow[node].algorithm) &&
        !s.inputs.contains("Image") && node < d.workflowInputs.size()) {
      const int source = d.workflowInputs[node];
      if (source == NodeIndex::PrimarySource ||
          (source >= 0 && source < d.workflow.size() && outputType(d.workflow[source]) == "Image"))
        setInputBinding(s, "Image", {source, source >= 0 ? QString("image") : QString()});
    }
    return resolveNodeInputs(d.workflow, workflowConnections(d), node, s, d.models);
  };
  if (!d.sharedNodeSettings.isEmpty()) {
    if (d.sharedNodeSettings.size() != d.workflow.size())
      invalidGraph(QStringLiteral("公共范围数量无效"));
    if (!d.rangeOverrides.value(node)) return resolved(d.sharedNodeSettings[node]);
  }
  if (!d.nodeSettings.isEmpty()) {
    if (d.nodeSettings.size() != d.workflow.size())
      invalidGraph(QStringLiteral("节点范围数量无效"));
    return resolved(d.nodeSettings[node]);
  }
  NodeSettings settings;
  if (d.workflow[node].templatePath.isEmpty() &&
      (d.workflow[node].algorithm == Algorithm::ShapeMatch ||
       d.workflow[node].algorithm == Algorithm::NccMatch))
    settings.templateRoi = d.roi;
  else if (d.roi.kind != RoiKind::None) {
    settings.scope = ScopeMode::Manual;
    settings.roi = d.roi;
  }
  return resolved(settings);
}

int workflowOutputNode(const Document& d) {
  return d.workflowOutput == NodeIndex::PrimarySource ? d.workflow.size() - 1 : d.workflowOutput;
}

NodeSettings resolveNodeInputs(const QVector<Parameters>& workflow,
                               const QVector<QVector<int>>& links, int target,
                               NodeSettings settings, const QVector<ModelResource>& models) {
  if (target < 0 || target >= workflow.size()) return settings;
  const auto& p = workflow[target];
  const auto ancestors = workflowAncestors(links, target);
  auto unique = [&](const auto& accepts) {
    int selected = -2;
    for (int source : ancestors)
      if (source >= 0 && source < workflow.size() && accepts(source)) {
        if (selected >= 0) return -2;
        selected = source;
      }
    return selected;
  };
  if (typedInputTool(p.algorithm)) {
    for (bool second : {false, true}) {
      if (second && !needsSecondInput(p)) continue;
      auto& selected = second ? settings.dataB : settings.dataA;
      auto accepts = [&](int source) {
        const auto type = outputType(workflow[source]);
        if (!acceptsData(p.algorithm, type, second)) return false;
        if (calibrationTool(p.algorithm) || captureTool(p.algorithm)) {
          if (!sourceTool(workflow[source].algorithm)) return false;
          if (p.algorithm == Algorithm::StereoRectify) {
            const auto expected =
                !second && p.options["multiView"].toInt() ? QString("MultiView") : QString("Image");
            return type == expected && source != (second ? settings.dataA : settings.dataB);
          }
        }
        return true;
      };
      if (selected < 0) selected = unique(accepts);
    }
  }
  // Optional inputs only resolve after their corresponding mode is requested.
  if (settings.scope == ScopeMode::Region && settings.regionSource < 0)
    settings.regionSource = unique([&](int source) {
      return outputType(workflow[source]) == "Region";
    });
  if (settings.poseSource == -2)
    settings.poseSource = unique([&](int source) {
      return outputType(workflow[source]) == "Match";
    });
  if (calibrationConsumer(p.algorithm) && settings.calibrationSource == -2) {
    QVector<int> candidates;
    for (int source : ancestors)
      if (source >= 0 && source < workflow.size() &&
          calibrationLink(workflow[source].algorithm, p.algorithm))
        candidates.append(source);
    if (candidates.size() == 1)
      settings.calibrationSource = candidates.first();
    else if (candidates.isEmpty() && !p.calibrationArtifact.isEmpty())
      settings.calibrationSource = -1;
  }
  if (settings.modelId.isEmpty() &&
      (p.algorithm == Algorithm::ShapeMatch || p.algorithm == Algorithm::NccMatch)) {
    QStringList candidates;
    for (const auto& model : models)
      if (model.algorithm == p.algorithm && !model.independent) candidates.append(model.id);
    if (candidates.size() == 1) settings.modelId = candidates.first();
  }
  // Explicit named bindings are authoritative, including invalid/missing
  // selections. Never silently redirect them after node deletion/mode changes.
  for (const auto& port : inputPorts(p)) {
    if (settings.inputs.contains(port.key)) {
      setInputBinding(settings, port.key, settings.inputs[port.key]);
      continue;
    }
    if (!port.required && !(port.key == "Region" && settings.scope == ScopeMode::Region) &&
        !(port.key == "Match" && settings.poseSource != -1))
      continue;
    auto ref = inputBinding(settings, port.key);
    if (ref.node < 0 && port.key == "ObjectB" &&
        (p.algorithm == Algorithm::StereoDisparity || p.algorithm == Algorithm::DisparityFilter ||
         p.algorithm == Algorithm::StereoRectify && p.options["multiView"].toInt()))
      ref.node = settings.dataA;
    QVector<OutputBinding> candidates;
    const QString preferred =
        p.algorithm == Algorithm::StereoRectify || p.algorithm == Algorithm::StereoDisparity
            ? (port.key == "ObjectA" ? "left" : "right")
        : p.algorithm == Algorithm::DisparityFilter
            ? (port.key == "ObjectA" ? "disparity" : "score")
        : p.algorithm == Algorithm::StereoReconstruct
            ? (port.key == "ObjectA" ? "disparity" : "geometry")
            : QString();
    for (int node : ancestors) {
      if (node < 0 || (ref.node >= 0 && node != ref.node)) continue;
      auto outputs = compatibleOutputs(workflow[node], p, port.key);
      // Retain the primary typed result in legacy bindings. New selections
      // explicitly name a scalar/raster and therefore bypass this migration.
      if (ref.node >= 0) {
        for (const auto& out : outputs)
          if (out.key == "result") {
            outputs = {out};
            break;
          }
      }
      if (!preferred.isEmpty()) {
        for (const auto& out : outputs)
          if (out.key == preferred) {
            outputs = {out};
            break;
          }
      }
      for (const auto& out : outputs) {
        const auto left = inputBinding(settings, "ObjectA");
        if (port.key == "ObjectB" &&
            (p.algorithm == Algorithm::StereoRectify ||
             p.algorithm == Algorithm::StereoDisparity) &&
            left.node == node && left.output == out.key)
          continue;
        candidates.append({node, out.key});
      }
    }
    if (candidates.size() == 1) setInputBinding(settings, port.key, candidates.first());
  }
  return settings;
}

}  // namespace workbench
