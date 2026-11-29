// Copyright 2026 MVKit contributors
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <QHash>
#include <QPair>
#include <QPointF>
#include <QStringList>
#include <QVector>

#include "model/document.hpp"
#include "model/workflow_ports.hpp"
#include "runtime/execution.hpp"

namespace workbench {

enum class SampleRunState {
  Idle = 0,
  Queued = 1,
  Running = 2,
  Succeeded = 3,
  Failed = 4,
};

struct ImageResource {
  QString id;
  Document document;
  Result result;
  quint64 version = 0;
  bool checked = false;
  quint64 resultVersion = 0;
  Result workflowResult;
  quint64 workflowResultVersion = 0;
  SampleRunState batchState = SampleRunState::Idle;
  quint64 baseVersion = 0;
  Result deliveryResult;
  QString deliveryUtc;
  quint64 deliveryVersion = 0;
  bool deliveryWorkflow = false;
  QJsonObject deliveryProvenance;
};

struct EditState {
  Document document;
  QVector<ImageResource> images;
  QVector<Parameters> workflow;
  QStringList ids, aliases;
  QVector<NodeSettings> sharedRanges, basicRanges;
  QVector<ModelResource> models;
  QVector<int> inputs;
  QVector<QVector<int>> links;
  QVector<QPointF> positions;
  Parameters basicParameters;
  QString debugId, inputKey;
  QHash<QString, QString> preferredInputs;
  int active = -1, selected = -1, output = NodeIndex::Unconnected, role = 0, matchingTab = 0;
  bool workflowMode = true;
  QByteArray key;
};

// Pure non-widget project, sample, and workflow graph session state.
struct StudioSession {
  Document document;
  Result result;
  QVector<ImageResource> images;
  int activeImage = -1;

  QVector<Parameters> workflow;
  QStringList workflowIds, workflowAliases;
  QString debugNodeId;
  QVector<NodeSettings> sharedRanges;
  QVector<NodeSettings> workbenchRanges = QVector<NodeSettings>(toolSlotCount);
  QVector<ModelResource> models;
  QVector<int> workflowInputs;
  QVector<QVector<int>> workflowLinks;
  QVector<QPointF> workflowPositions;
  int workflowOutput = NodeIndex::Unconnected;
  Parameters workbenchParameters;
  int selectedStep = -1;
  bool workflowMode = false;
  bool dark = false;

  quint64 revision = 0;
  bool persistSettings = true;
  bool syncing = false;
  bool dirty = false;
  QString projectPath, lastError;
  bool copyOriginalDataOnSave = false;
  QVector<QPair<Algorithm, bool>> recentTools;

  QString activeInputKey;
  bool syncingInputTrack = false;
  QHash<QString, QString> inputPreviewViews, preferredInputs;

  bool nodeContext() const { return workflowMode || !debugNodeId.isEmpty(); }

  WorkflowGraphView workflowGraph() const { return {workflow, workflowInputs, workflowLinks}; }

  NodeSettings rangeForNode(int index) const;
  QStringList nodeNames() const;
  int activeInputNode() const;
  QVector<int> inputGroupNodes() const;
  QVector<int> trackSamples(bool wholeGroup = false) const;
  int inputGroupTarget() const;
  int inputPreviewFrame(const SourceData& cell, const QString& binding) const;
  Parameters portParameters(int node) const;
  NodeSettings effectiveRange() const;
  NodeSettings& editableRange();
  ModelResource* currentModel();
  const ModelResource* currentModel() const;
  void prepareSnapshot(Document& snapshot) const;
  Result resultForNode(int index) const;
};

}  // namespace workbench
