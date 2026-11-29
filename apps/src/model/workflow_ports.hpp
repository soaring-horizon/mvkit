// Copyright 2026 MVKit contributors
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <functional>

#include "model/document.hpp"

namespace workbench {

struct OutputPort {
  QString key, label, type;
};

struct InputPort {
  QString key, label;
  QStringList types;
  bool required = true;
};

// Lightweight read-only view of workflow topology; avoids constructing partial
// Document objects just to validate or query graph reachability.
struct WorkflowGraphView {
  const QVector<Parameters>& workflow;
  const QVector<int>& inputs;
  const QVector<QVector<int>>& links;

  WorkflowGraphView(const QVector<Parameters>& workflowNodes, const QVector<int>& nodeInputs,
                    const QVector<QVector<int>>& nodeLinks)
      : workflow(workflowNodes), inputs(nodeInputs), links(nodeLinks) {}

  WorkflowGraphView(const Document& document)
      : workflow(document.workflow),
        inputs(document.workflowInputs),
        links(document.workflowLinks) {}
};

// Schemas are available before execution. Preview selection never changes them.
QVector<OutputPort> outputPorts(const Parameters& parameters);
QString outputSummary(const Parameters& parameters);
QVector<InputPort> inputPorts(const Parameters& parameters);
QVector<OutputPort> compatibleOutputs(const Parameters& source, const Parameters& target,
                                      const QString& slot);
OutputBinding inputBinding(const NodeSettings& settings, const QString& slot);
void setInputBinding(NodeSettings& settings, const QString& slot, OutputBinding binding);
void remapInputBindings(NodeSettings& settings, const std::function<int(int)>& remap);

QVector<int> workflowSources(WorkflowGraphView graph);
QVector<QVector<int>> workflowConnections(WorkflowGraphView graph);
QVector<int> workflowAncestors(const QVector<QVector<int>>& links, int target);
QVector<int> workflowInputSources(const QVector<QVector<int>>& links, int target);
QVector<int> workflowImageSources(WorkflowGraphView graph, int target);
QVector<int> workflowObjectSources(WorkflowGraphView graph, int target, const QString& type);
QVector<int> workflowOrder(WorkflowGraphView graph, bool allowDraft = false);
NodeSettings workflowNodeSettings(const Document& document, int node);
int workflowOutputNode(const Document& document);
NodeSettings resolveNodeInputs(const QVector<Parameters>& workflow,
                               const QVector<QVector<int>>& links, int target,
                               NodeSettings settings, const QVector<ModelResource>& models = {});

struct NodeOutput;
NodeOutput selectOutput(const NodeOutput& source, const QString& key);

}  // namespace workbench
