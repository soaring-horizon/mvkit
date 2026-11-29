// Copyright 2026 MVKit contributors
// SPDX-License-Identifier: Apache-2.0
#include "ui/shell/studio_session.hpp"

#include <QJsonArray>
#include <QSet>
#include <algorithm>
#include <stdexcept>

#include "model/input_data.hpp"
#include "model/sample_inputs.hpp"
#include "operators/operator_registry.hpp"
#include "operators/range_model.hpp"

namespace workbench {
namespace {

bool isMatchingAlgorithm(Algorithm a) {
  return a == Algorithm::ShapeMatch || a == Algorithm::NccMatch;
}

}  // namespace

NodeSettings StudioSession::rangeForNode(int index) const {
  const auto settings = document.rangeOverrides.value(index) ? document.nodeSettings.value(index)
                                                             : sharedRanges.value(index);
  return resolveNodeInputs(workflow, workflowLinks, index, settings, models);
}

QStringList StudioSession::nodeNames() const {
  return workflowNodeNames(workflow, workflowAliases);
}

int StudioSession::inputPreviewFrame(const SourceData& cell, const QString& binding) const {
  return std::max(0, cell.views.indexOf(inputPreviewViews.value(binding, "left")));
}

int StudioSession::activeInputNode() const {
  if (selectedStep >= 0 && selectedStep < workflow.size() &&
      sourceTool(workflow[selectedStep].algorithm)) {
    return selectedStep;
  }
  const QVector<int> group = inputGroupNodes();
  for (int i : group) {
    if (sourceTool(workflow[i].algorithm) &&
        workflow[i].options.value("binding").toString() == activeInputKey) {
      return i;
    }
  }
  const auto preferred = preferredInputs.value(workflowIds.value(selectedStep));
  for (int i : group) {
    if (sourceTool(workflow[i].algorithm) &&
        workflow[i].options.value("binding").toString() == preferred) {
      return i;
    }
  }
  for (int i : group) {
    if (sourceTool(workflow[i].algorithm)) return i;
  }
  return -1;
}

QVector<int> StudioSession::inputGroupNodes() const {
  int seed = selectedStep;
  if (seed < 0 || seed >= workflow.size()) {
    seed = -1;
    for (int i = 0; i < workflow.size(); ++i) {
      if (sourceTool(workflow[i].algorithm) &&
          workflow[i].options.value("binding").toString() == activeInputKey) {
        seed = i;
      }
    }
    if (seed < 0) seed = workflowOutput;
  }
  if (seed < 0 || seed >= workflow.size()) return {};
  QSet<int> seen{seed};
  QVector<int> queue{seed};
  for (int q = 0; q < queue.size(); ++q) {
    for (int i = 0; i < workflow.size(); ++i) {
      if (!seen.contains(i) && (workflowLinks.value(queue[q]).contains(i) ||
                                workflowLinks.value(i).contains(queue[q]))) {
        seen.insert(i);
        queue.append(i);
      }
    }
  }
  std::sort(queue.begin(), queue.end());
  return queue;
}

QVector<int> StudioSession::trackSamples(bool wholeGroup) const {
  const int input = activeInputNode();
  QVector<int> out;
  if (input < 0) {
    bool explicitSources = false;
    for (const auto& node : workflow)
      explicitSources |= sourceTool(node.algorithm);
    if (!explicitSources) {
      for (int i = 0; i < images.size(); ++i)
        out.append(i);
    }
    return out;
  }
  QVector<int> sources;
  if (wholeGroup) {
    for (int i : inputGroupNodes()) {
      if (sourceTool(workflow[i].algorithm)) sources.append(i);
    }
  } else {
    sources.append(input);
  }
  for (int row = 0; row < images.size(); ++row) {
    const auto& d = row == activeImage ? document : images[row].document;
    bool found = false;
    for (int node : sources) {
      const auto key = workflow[node].options.value("binding").toString();
      if (d.sourceInputs.contains(key)) {
        found |= wholeGroup || !d.sourceInputs[key].frames.isEmpty();
        continue;
      }
      if (d.sourceInputs.isEmpty()) {
        const auto cell = resolveSourceData(d, key);
        found |= !cell.frames.isEmpty() &&
                 cell.sequence == (workflow[node].algorithm == Algorithm::SequenceInput) &&
                 cell.views.isEmpty() != multiViewInput(workflow[node]);
      }
    }
    if (found) out.append(row);
  }
  return out;
}

int StudioSession::inputGroupTarget() const {
  const auto group = inputGroupNodes();
  if (activeInputNode() < 0) return -1;
  if (group.contains(workflowOutput)) return workflowOutput;
  int target = activeInputNode();
  for (int node : group) {
    bool used = false;
    for (int other : group)
      used |= workflowLinks.value(other).contains(node);
    if (!used) target = node;
  }
  return target;
}

Parameters StudioSession::portParameters(int node) const {
  auto p = workflow[node];
  if (!multiViewInput(p) || p.options.contains("viewRoles")) return p;
  const auto key = p.options.value("binding").toString();
  QStringList roles;
  auto inspect = [&](const Document& d) {
    if (!roles.isEmpty() || !d.sourceInputs.contains(key)) return;
    roles = d.sourceInputs[key].views;
  };
  if (activeImage >= 0) inspect(document);
  for (const auto& item : images)
    inspect(item.document);
  if (roles.size() >= 2) p.options["viewRoles"] = QJsonArray::fromStringList(roles);
  return p;
}

NodeSettings StudioSession::effectiveRange() const {
  const int i = nodeContext() ? selectedStep : int(document.parameters.algorithm);
  if (i < 0) return {};
  if (nodeContext()) return rangeForNode(i);
  auto settings = document.workbenchOverrides.value(i) ? document.workbenchRanges.value(i)
                                                       : workbenchRanges.value(i);
  if (settings.modelId.isEmpty() && isMatchingAlgorithm(document.parameters.algorithm)) {
    QStringList candidates;
    for (const auto& model : models) {
      if (model.independent && model.algorithm == document.parameters.algorithm) {
        candidates.append(model.id);
      }
    }
    if (candidates.size() == 1) settings.modelId = candidates.first();
  }
  return settings;
}

NodeSettings& StudioSession::editableRange() {
  const int i = nodeContext() ? selectedStep : int(document.parameters.algorithm);
  if (nodeContext()) {
    document.nodeSettings.resize(workflow.size());
    document.rangeOverrides.resize(workflow.size());
    return document.rangeOverrides.value(i) ? document.nodeSettings[i] : sharedRanges[i];
  }
  document.workbenchRanges.resize(toolSlotCount);
  document.workbenchOverrides.resize(toolSlotCount);
  return document.workbenchOverrides.value(i) ? document.workbenchRanges[i] : workbenchRanges[i];
}

ModelResource* StudioSession::currentModel() {
  const auto key = effectiveRange().modelId;
  for (auto& m : models) {
    if (m.id == key && m.independent == !nodeContext()) return &m;
  }
  return nullptr;
}

const ModelResource* StudioSession::currentModel() const {
  const auto* model = findModel(models, effectiveRange().modelId);
  return model && model->independent == !nodeContext() ? model : nullptr;
}

void StudioSession::prepareSnapshot(Document& d) const {
  if (nodeContext() && !workflowMode && (selectedStep < 0 || selectedStep >= workflow.size()))
    throw std::runtime_error("节点已删除，请重新选择流程节点");
  d.workflowLabels = nodeNames();
  d.sharedNodeSettings = sharedRanges;
  if (d.runWorkflow) d.roi = {};
  d.modelsRequired = true;
  d.models = models;
  d.calibrationInputs = {};
  if (d.runWorkflow) {
    for (int node = 0; node < d.workflow.size(); ++node) {
      if (calibrationTool(d.workflow[node].algorithm) &&
          d.workflow[node].algorithm != Algorithm::MonoCalibration) {
        const int source = workflowNodeSettings(d, node).dataA;
        if (source < 0 || source >= d.workflow.size() || !sourceTool(d.workflow[source].algorithm))
          continue;
        const auto binding = d.workflow[source].options["binding"].toString();
        if (d.calibrationInputs.contains(binding)) continue;
        QJsonArray samples;
        for (int row = 0; row < images.size(); ++row) {
          if (images[row].checked) {
            const auto cell =
                resolveSourceData(row == activeImage ? document : images[row].document, binding);
            if (cell.frames.isEmpty()) continue;
            samples.append(QJsonObject{{"sampleId", images[row].id},
                                       {"sequence", cell.sequence},
                                       {"views", QJsonArray::fromStringList(cell.views)},
                                       {"files", QJsonArray::fromStringList(cell.paths)},
                                       {"keys", QJsonArray::fromStringList(cell.keys)}});
          }
        }
        d.calibrationInputs[binding] = samples;
      }
    }
  }
  d.coordinateFrame = d.imagePath;
  const int a = int(d.parameters.algorithm);
  d.activeRange =
      d.workbenchOverrides.value(a) ? d.workbenchRanges.value(a) : workbenchRanges.value(a);
  if (!d.runWorkflow && !nodeContext()) d.activeRange = effectiveRange();
  d.applyActiveRange = !d.runWorkflow;
  QStringList ids;
  if (d.runWorkflow) {
    for (int i = 0; i < workflow.size(); ++i) {
      const auto id = workflowNodeSettings(d, i).modelId;
      ids << id;
      if (id.isEmpty() && isMatchingAlgorithm(workflow[i].algorithm)) {
        for (const auto& model : models) {
          if (!model.independent && model.algorithm == workflow[i].algorithm) ids << model.id;
        }
      }
    }
  } else {
    ids << d.activeRange.modelId;
  }
  d.models.clear();
  for (const auto& m : models) {
    if (ids.contains(m.id)) d.models.append(m);
  }
}

Result StudioSession::resultForNode(int index) const {
  Result inspected;
  if (index == NodeIndex::PrimarySource && document.hasImage()) {
    inspected.outputImage = document.image;
    inspected.preview = document.preview;
    inspected.pipeline = QStringLiteral("原始图像");
    return inspected;
  }
  if (activeImage < 0 || images[activeImage].workflowResultVersion != images[activeImage].version) {
    return inspected;
  }
  const auto& flow = images[activeImage].workflowResult;
  if (index < 0 || index >= flow.nodeOutputs.size()) return inspected;
  const auto& output = flow.nodeOutputs[index];
  inspected.pipeline = nodeNames().value(index);
  inspected.error = output.error;
  if (output.state == NodeState::Success || !output.objects.isEmpty() ||
      !output.instances.isEmpty()) {
    inspected.spatial = output.spatial;
    inspected.outputImage = output.outputImage;
    inspected.preview = output.preview;
    inspected.objects = output.objects;
    inspected.instances = output.instances;
    inspected.measureName = output.measureName;
    inspected.algorithmMs = output.algorithmMs;
    inspected.totalMs = output.totalMs;
    inspected.steps = flow.steps;
  }
  return inspected;
}

}  // namespace workbench
