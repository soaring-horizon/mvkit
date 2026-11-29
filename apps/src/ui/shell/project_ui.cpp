// Copyright 2026 MVKit contributors
// SPDX-License-Identifier: Apache-2.0
#include "ui/shell/main_window.hpp"
#include "ui/shell/shell_state.hpp"
#include "ui/views/image_view.hpp"
#include "ui/widgets/basic_parameter_panel.hpp"
#include "ui/widgets/filmstrip_widget.hpp"
#include <algorithm>
#include <iterator>
#include "io/project_io.hpp"
#include "model/project_state.hpp"
#include "ui/dialogs/sample_projects.hpp"
#include "model/metadata_limits.hpp"
#include "operators/operator_registry.hpp"
#include "operators/range_model.hpp"
#include "ui/views/workflow_view.hpp"
#include <QAction>
#include <QComboBox>
#include <QFileInfo>
#include <QJsonArray>
#include <QLabel>
#include <QSet>
#include <QTabBar>
#include <QTimer>
#include <QUuid>
#include <algorithm>
#include <cmath>
#include <stdexcept>

#include "model/workflow_ports.hpp"
#include "io/document_json.hpp"

namespace workbench {
namespace {
QString imageId() {
  return QUuid::createUuid().toString(QUuid::WithoutBraces);
}

void requireAvailable(const QJsonObject& object, const QString& path,
                      const std::atomic_bool& cancelled) {
  const auto missing = missingProjectResources(object, path, &cancelled);
  if (!missing.isEmpty())
    throw std::runtime_error(
        (QStringLiteral("缺失资源，请恢复原文件路径后重试：\n") + missing.join('\n'))
            .toUtf8()
            .constData());
}
}  // namespace

bool MainWindow::openPath(const QString& path, bool project) {
  if (ui_->loading || ui_->execution.busy() || ui_->runQueue.active()) return false;
  ui_->autoPreview->stop();
  return guard(QStringLiteral("打开"), [&] {
    if (!project) {
      Document document;
      loadResources(QStringLiteral("读取图像及校验像素…"),
                    [&document, path](const std::atomic_bool&) {
                      document = loadImage(path);
                    });
      installDocument(std::move(document));
    } else {
      QJsonObject object;
      loadResources(QStringLiteral("读取工程配置及检查资源…"),
                    [&object, path](const std::atomic_bool& cancelled) {
                      object = readProjectConfiguration(path);
                      if (!cancelled.load()) requireAvailable(object, path, cancelled);
                    });
      installProjectConfiguration(object, path);
    }
    resetEditHistory();
    log(QStringLiteral("已打开：") + path);
  });
}

void MainWindow::installProjectConfiguration(const QJsonObject& object, const QString& path) {
  if (object["angleConvention"] != "image-clockwise")
    throw std::runtime_error("不支持的位姿角度约定");
  const auto entries = object["images"].toArray();
  QVector<ImageResource> loaded;
  Parameters basicParameters;
  QVector<Parameters> flow;
  loadResources(QStringLiteral("读取工程样本及标定资源…"), [&](const std::atomic_bool& cancelled) {
    for (const auto& value : entries) {
      if (cancelled.load()) return;
      if (!value.isObject()) throw std::runtime_error("图像资源无效");
      const auto entry = value.toObject();
      auto document = documentFromJson(entry, path, true, &cancelled);
      if (cancelled.load()) return;
      const auto expected = entry["imagePixelSha256"].toString();
      if (!expected.isEmpty() && expected != document.pixelKey)
        throw std::runtime_error("参考图像像素已改变，请重新绑定样本");
      const auto id = entry["resourceId"].toString();
      if (id.isEmpty() || id.size() > 128) throw std::runtime_error("样本身份无效");
      for (const auto& existing : loaded)
        if (!id.isEmpty() && existing.id == id) throw std::runtime_error("样本身份重复");
      if (entry.contains("runSelected") && !entry["runSelected"].isBool())
        throw std::runtime_error("运行选择标识无效");
      loaded.append({id, std::move(document), {}, 0, entry["runSelected"].toBool(true)});
    }
    if (cancelled.load()) return;
    basicParameters = parametersFromJson(object["basicParameters"].toObject(), path, true);
    for (const auto& value : object["workflow"].toArray()) {
      if (cancelled.load()) return;
      if (flow.size() >= 32) throw std::runtime_error("流程节点过多");
      flow.append(parametersFromJson(value.toObject()["parameters"].toObject(), path, true));
    }
  });
  QStringList ids, aliases;
  const auto storedIds = object["nodeIds"].toArray();
  const auto storedAliases = object["nodeAliases"].toArray();
  if (storedIds.size() != flow.size() || storedAliases.size() != flow.size())
    throw std::runtime_error("节点身份数量无效");
  for (int i = 0; i < flow.size(); ++i) {
    const auto id = storedIds[i].toString();
    const auto alias = storedAliases[i].toString().trimmed();
    if (id.isEmpty() || id.size() > 128 || ids.contains(id) || alias.size() > 80 ||
        alias.contains('\n') || alias.contains('\r') || alias.contains('\t') ||
        alias == operatorDefinition(flow[i].algorithm).name + "-")
      throw std::runtime_error("节点身份或名称无效");
    ids.append(id);
    aliases.append(alias);
  }
  if (workflowNodeNames(flow, aliases) != aliases)
    throw std::runtime_error("节点名称必须保留算子前缀且不可重复");
  QVector<int> rawInputs;
  if (object.contains("workflowInputs")) {
    const auto array = object["workflowInputs"].toArray();
    if (array.size() != flow.size()) throw std::runtime_error("节点输入数量无效");
    for (const auto& value : array) {
      if (!value.isDouble() || value.toDouble() != value.toInt(-99))
        throw std::runtime_error("节点输入无效");
      rawInputs.append(value.toInt());
    }
  }
  QVector<QVector<int>> rawLinks;
  auto sources = workflowSources(WorkflowGraphView(flow, rawInputs, rawLinks));
  if (object.contains("workflowLinks")) {
    const auto array = object["workflowLinks"].toArray();
    if (array.size() != flow.size()) throw std::runtime_error("节点连线数量无效");
    for (const auto& value : array) {
      if (!value.isArray() || value.toArray().size() > 33) throw std::runtime_error("节点连线无效");
      QVector<int> dependencies;
      for (const auto& source : value.toArray()) {
        if (!source.isDouble() || source.toDouble() != source.toInt(-99) ||
            dependencies.contains(source.toInt()))
          throw std::runtime_error("节点连线无效");
        dependencies.append(source.toInt());
      }
      rawLinks.append(dependencies);
    }
  }
  const auto links = workflowConnections(WorkflowGraphView(flow, sources, rawLinks));
  const WorkflowGraphView graph(flow, sources, links);
  workflowOrder(graph, true);
  const int outputNode = object["workflowOutput"].toInt(-99);
  if (outputNode < NodeIndex::Unconnected || outputNode == NodeIndex::PrimarySource ||
      outputNode >= flow.size())
    throw std::runtime_error("流程输出节点无效");
  for (auto& image : loaded) {
    auto& doc = image.document;
    if (doc.nodeSettings.size() != flow.size()) throw std::runtime_error("图像的节点范围数量无效");
    for (int i = 0; i < flow.size(); ++i) {
      const auto& s = doc.nodeSettings[i];
      validateRoi(s.roi, doc.preview.width(), doc.preview.height());
      validateRoi(s.templateRoi, doc.preview.width(), doc.preview.height());
      if (s.scope == ScopeMode::Region && s.regionSource >= 0 &&
          !workflowObjectSources(graph, i, "Region").contains(s.regionSource))
        throw std::runtime_error("区域输入必须是连线可达的上游区域");
    }
  }
  QVector<QPointF> positions;
  for (const auto& value : object["workflowPositions"].toArray()) {
    const auto a = value.toArray();
    if (a.size() != 2 || !a[0].isDouble() || !a[1].isDouble() || !std::isfinite(a[0].toDouble()) ||
        !std::isfinite(a[1].toDouble()) || std::abs(a[0].toDouble()) > 1e6 ||
        std::abs(a[1].toDouble()) > 1e6)
      throw std::runtime_error("节点位置无效");
    positions.append(QPointF(a[0].toDouble(), a[1].toDouble()));
  }
  if (!positions.isEmpty() && positions.size() != flow.size() + 1)
    throw std::runtime_error("节点位置数量无效");
  const int index = object["active"].toInt(0);
  if (loaded.isEmpty() ? index != -1 : (index < 0 || index >= loaded.size()))
    throw std::runtime_error("工程活动图像无效");
  QVector<NodeSettings> common, workbench;
  for (const auto& entry : object["sharedRanges"].toArray())
    common.append(nodeSettingsFromJson(entry.toObject()));
  for (const auto& entry : object["workbenchRanges"].toArray())
    workbench.append(nodeSettingsFromJson(entry.toObject()));
  if (common.size() != flow.size() || workbench.size() != toolSlotCount)
    throw std::runtime_error("公共范围数量无效");
  for (const auto& resource : loaded)
    if (resource.document.rangeOverrides.size() != flow.size() ||
        resource.document.workbenchOverrides.size() != toolSlotCount ||
        resource.document.workbenchRanges.size() != toolSlotCount)
      throw std::runtime_error("逐图覆盖数量无效");
  QVector<ModelResource> models;
  loadResources(QStringLiteral("读取冻结模型…"),
                [&models, object, path](const std::atomic_bool& cancelled) {
                  models = loadModels(object["models"].toArray(), path, &cancelled);
                });
  session_->sharedRanges = std::move(common);
  session_->workbenchRanges = std::move(workbench);
  session_->models = std::move(models);
  session_->images = std::move(loaded);
  session_->activeImage = -1;
  session_->document = {};
  session_->workbenchParameters = basicParameters;
  session_->document.parameters = session_->workbenchParameters;
  session_->result = {};
  session_->projectPath = QFileInfo(path).absoluteFilePath();
  session_->copyOriginalDataOnSave = false;
  session_->workflow = flow;
  session_->workflowIds = ids;
  session_->workflowAliases = workflowNodeNames(flow, aliases);
  session_->preferredInputs.clear();
  const auto tracks = object["inputTracks"].toObject();
  if (tracks.size() > 32) throw std::runtime_error("输入轨视图记录过多");
  for (auto it = tracks.begin(); it != tracks.end(); ++it) {
    if (!it.value().isString() || it.value().toString().size() > 128)
      throw std::runtime_error("输入轨视图记录无效");
    if (ids.contains(it.key())) session_->preferredInputs[it.key()] = it.value().toString();
  }
  session_->activeInputKey = object["activeInput"].toString();
  if (session_->activeInputKey.size() > 128) throw std::runtime_error("输入轨标识无效");
  session_->debugNodeId = object["debugNodeId"].toString();
  if (session_->debugNodeId.size() > 128) session_->debugNodeId.clear();
  session_->workflowInputs = sources;
  session_->workflowLinks = links;
  session_->workflowPositions = positions;
  session_->workflowOutput = outputNode;
  normalizeModelOwnership();
  ui_->workflowView->setSteps({}, -1);
  session_->selectedStep =
      std::clamp(object["selectedNode"].toInt(0), 0, std::max(0, session_->workflow.size() - 1));
  if (index >= 0)
    activateImage(index);
  else {
    ui_->view->setImage({});
    ui_->nodeView->setImage({});
    showResult({});
    refreshFilm();
  }
  if (object["mode"] == "workbench" && !session_->debugNodeId.isEmpty()) {
    session_->selectedStep = session_->workflowIds.indexOf(session_->debugNodeId);
    if (session_->selectedStep < 0) session_->selectedStep = NodeIndex::None;
  }
  ui_->matchingTabs->setCurrentIndex(0);
  if (object["mode"] == "workflow" && !session_->workflowMode)
    setWorkflowMode(true);
  else if (object["mode"] == "workbench" && session_->workflowMode)
    setWorkflowMode(false);
  if (session_->nodeContext() && session_->selectedStep >= 0 &&
      session_->selectedStep < session_->workflow.size()) {
    session_->document.parameters = session_->workflow[session_->selectedStep];
  }
  syncParameters();
  refreshWorkflow();
  refreshProperties();
  updateActions();
  setDirty(false);
  rememberProject(session_->projectPath);
  ui_->pendingOperator.clear();
  refreshExecutionTiming(true);
  setOperatorStatus(QStringLiteral("就绪"), "idle");
  setResultState(QStringLiteral("尚未运行"), "idle");
  ui_->taskStatus->setText(QStringLiteral("就绪"));
}

QJsonObject MainWindow::projectConfiguration(const QString& path) {
  storeActive();
  ProjectState state;
  for (const auto& resource : session_->images)
    state.samples.append({resource.id, resource.document, resource.checked});
  state.workflow = session_->workflow;
  state.nodeIds = session_->workflowIds;
  state.nodeNames = session_->workflowAliases;
  state.inputs = session_->workflowInputs;
  state.links = session_->workflowLinks;
  state.output = session_->workflowOutput;
  state.sharedRanges = session_->sharedRanges;
  state.basicRanges = session_->workbenchRanges;
  state.models = session_->models;
  state.basicParameters =
      session_->nodeContext() ? session_->workbenchParameters : session_->document.parameters;
  state.view = {session_->workflowMode ? QString("workflow") : QString("workbench"),
                session_->debugNodeId, session_->activeImage, session_->selectedStep,
                session_->workflowPositions};
  state.view.inputKey = session_->activeInputKey;
  for (const auto& id : session_->workflowIds)
    if (session_->preferredInputs.contains(id))
      state.view.preferredInputs[id] = session_->preferredInputs[id];
  return projectStateJson(state, path);
}

bool MainWindow::saveTo(const QString& path, bool copyOriginalData) {
  return guard(QStringLiteral("保存工程"), [&] {
    if (isBundledSamplePath(path))
      throw std::runtime_error("内置示例保留原样，请将工程另存到其他位置");
    const auto object = projectConfiguration(path);
    const bool copy = copyOriginalData;
    if (copy) {
      writeProjectWithOriginalData(object, path);
    } else {
      projectResources(object, path);
      writeProjectConfiguration(object, path);
    }
    session_->projectPath = QFileInfo(path).absoluteFilePath();
    session_->copyOriginalDataOnSave = copy;
    setDirty(false);
    rememberProject(session_->projectPath);
    log(QStringLiteral("工程已保存：") + path);
  });
}

bool MainWindow::openRelocatedProject(const QString& path, const QString& directory) {
  if (busy()) return false;
  return guard(QStringLiteral("恢复工程资源"), [&] {
    QJsonObject recovered;
    loadResources(QStringLiteral("按名称及内容指纹查找缺失资源…"),
                  [&recovered, path, directory](const std::atomic_bool& cancelled) {
                    recovered = relocateProjectResources(readProjectConfiguration(path), path,
                                                         directory, &cancelled);
                    if (!cancelled.load()) requireAvailable(recovered, path, cancelled);
                  });
    installProjectConfiguration(recovered, path);
    resetEditHistory();
    setDirty(true);
    log(QStringLiteral("资源引用已在内存中恢复；保存工程后才写入新路径。"));
  });
}
}  // namespace workbench
