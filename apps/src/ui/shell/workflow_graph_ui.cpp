// Copyright 2026 MVKit contributors
// SPDX-License-Identifier: Apache-2.0
#include "ui/shell/main_window.hpp"

#include <QAction>
#include <QComboBox>
#include <QDockWidget>
#include <QFileInfo>
#include <QLabel>
#include <QMenu>
#include <QSettings>
#include <QSignalBlocker>
#include <QSplitter>
#include <QStackedWidget>
#include <QTabBar>
#include <QToolButton>
#include <QTreeWidget>
#include <QUuid>
#include <algorithm>
#include <stdexcept>

#include "model/workflow_ports.hpp"
#include "operators/operator_registry.hpp"
#include "ui/shell/shell_state.hpp"
#include "ui/style/appearance.hpp"
#include "ui/style/operator_icons.hpp"
#include "ui/views/image_view.hpp"
#include "ui/views/model_view.hpp"
#include "ui/views/workflow_view.hpp"
#include "ui/widgets/basic_parameter_panel.hpp"
#include "ui/widgets/source_choice.hpp"

namespace workbench {
namespace {
constexpr int inputModeRole = Qt::UserRole + 1;

QString imageId() {
  return QUuid::createUuid().toString(QUuid::WithoutBraces);
}
}  // namespace

void MainWindow::rememberTool(Algorithm tool, bool multiView) {
  if (tool == Algorithm::StereoImage || tool == Algorithm::StructuredImage) return;
  const auto preset = qMakePair(tool, tool == Algorithm::ImageInput && multiView);
  session_->recentTools.removeAll(preset);
  session_->recentTools.prepend(preset);
  while (session_->recentTools.size() > 4)
    session_->recentTools.removeLast();
  qDeleteAll(ui_->recentGroup->takeChildren());
  for (const auto& recent : session_->recentTools) {
    const auto& op = operatorDefinition(recent.first);
    auto* item = new QTreeWidgetItem(ui_->recentGroup,
                                     {recent.second ? QStringLiteral("多视输入") : op.name});
    item->setData(0, Qt::UserRole, int(recent.first));
    item->setData(0, inputModeRole, recent.second);
    item->setToolTip(0,
                     recent.second ? QStringLiteral("创建一组具名相机视图的输入") : op.description);
    item->setIcon(0, studioIcon(operatorIconName(recent.second ? Algorithm::StereoImage : op.id)));
  }
  ui_->recentGroup->setHidden(false);
  ui_->recentGroup->setExpanded(true);
  refreshContext();
}

void MainWindow::setWorkflowMode(bool enabled) {
  const bool modeChanged = enabled != session_->workflowMode;
  if (modeChanged && ui_->modeLayoutReady) rememberModeLayout();
  if (enabled && !session_->workflowMode && session_->persistSettings) {
    QSettings settings;
    settings.setValue("window/workbenchLibrarySplit", ui_->librarySplit->saveState());
  }
  if (enabled != session_->workflowMode) {
    stopExecution();
    storeActive();
    if (!session_->nodeContext()) session_->workbenchParameters = session_->document.parameters;
  }
  session_->workflowMode = enabled;
  if (!enabled && !session_->debugNodeId.isEmpty())
    session_->selectedStep = session_->workflowIds.indexOf(session_->debugNodeId);
  if (!enabled && session_->selectedStep < 0 && !session_->debugNodeId.isEmpty())
    session_->selectedStep = -3;
  if (!session_->nodeContext())
    session_->document.parameters = session_->workbenchParameters;
  else if (session_->selectedStep >= 0 && session_->selectedStep < session_->workflow.size())
    session_->document.parameters = session_->workflow[session_->selectedStep];
  syncParameters();
  ui_->nodeOutputDock->setVisible(enabled);
  ui_->canvasHeader->setVisible(enabled);
  ui_->parameterPanel->show();
  ui_->centerTab->setTabText(0, enabled ? QStringLiteral("工作流") : QStringLiteral("2D视图"));
  ui_->centerTab->setTabIcon(0, studioIcon(enabled ? "flow" : "view-2d"));
  ui_->nodeInput->setVisible(true);
  ui_->library->setDragEnabled(enabled);
  ui_->workbenchMode->setChecked(!enabled);
  ui_->workflowModeButton->setChecked(enabled);
  if (auto* a = findChild<QAction*>("workbenchModeAction")) a->setChecked(!enabled);
  if (auto* a = findChild<QAction*>("workflowModeAction")) a->setChecked(enabled);
  ui_->centerPages->setCurrentIndex(enabled ? 1 : 0);
  updateViews();
  if (enabled && session_->selectedStep >= 0 &&
      session_->selectedStep < session_->workflow.size()) {
    session_->document.parameters = session_->workflow[session_->selectedStep];
    syncParameters();
  }
  if (!enabled) {
    ui_->view->setImageName(session_->document.hasImage()
                                ? QFileInfo(session_->document.imagePath).fileName()
                                : QString());
    inspectResult(session_->result);
  }
  if (!session_->nodeContext()) {
    session_->result =
        session_->activeImage >= 0 && session_->images[session_->activeImage].resultVersion ==
                                          session_->images[session_->activeImage].baseVersion
            ? session_->images[session_->activeImage].result
            : Result{};
    ui_->view->setImage(session_->document.preview);
    ui_->view->setRoi(currentNodeRoi());
    showResult(session_->result);
  }
  refreshWorkflow();
  refreshContext();
  if (modeChanged || !ui_->modeLayoutReady) restoreModeLayout();
  ui_->modeLayoutReady = true;
  refreshFilm();
  updateActions();
}

void MainWindow::refreshWorkflow() {
  if (ui_->nodeSearch) {
    const QSignalBlocker block(ui_->nodeSearch);
    ui_->nodeSearch->clear();
    const auto names = session_->nodeNames();
    for (int i = 0; i < names.size(); ++i)
      ui_->nodeSearch->addItem(names[i], session_->workflowIds[i]);
    ui_->nodeSearch->setCurrentIndex(-1);
  }
  {
    QSignalBlocker block(ui_->workflowOutputChoice);
    ui_->workflowOutputChoice->clear();
    ui_->workflowOutputChoice->addItem(QStringLiteral("输出 · 未指定"), -2);
    const auto names = session_->nodeNames();
    for (int i = 0; i < names.size(); ++i)
      ui_->workflowOutputChoice->addItem(QStringLiteral("输出 · ") + names[i], i);
    ui_->workflowOutputChoice->setCurrentIndex(
        ui_->workflowOutputChoice->findData(session_->workflowOutput));
    ui_->workflowOutputChoice->setToolTip(ui_->workflowOutputChoice->currentText() +
                                          QStringLiteral("\n选择流程运行及导出的结果节点"));
    ui_->workflowOutputChoice->updateGeometry();
  }
  QVector<int> regions, poses, dataA, dataB;
  QVector<NodeSettings> bindings;
  for (int i = 0; i < session_->workflow.size(); ++i) {
    const auto r = rangeForNode(i);
    regions.append(r.scope == ScopeMode::Region ? r.regionSource : -1);
    poses.append(r.poseSource);
    dataA.append(r.dataA);
    dataB.append(r.dataB);
    bindings.append(r);
  }
  QVector<Parameters> portWorkflow;
  for (int i = 0; i < session_->workflow.size(); ++i)
    portWorkflow.append(session_->portParameters(i));
  ui_->workflowView->setSteps(portWorkflow, session_->selectedStep, session_->workflowInputs,
                              session_->workflowPositions, session_->workflowLinks, regions,
                              session_->workflowOutput, poses, session_->nodeNames(), dataA, dataB,
                              bindings);
  syncInputTrack();
  refreshInputChoices();
  refreshContext();
  syncGeometryUi();
  if (session_->nodeContext()) {
    ui_->imageTitle->setText(QStringLiteral("工作流 · %1 个节点 · 拖入算子，拖动端口连线")
                                 .arg(session_->workflow.size()));
    refreshNodeOutput();
  }
}

void MainWindow::addWorkflowNode(Algorithm tool, QPointF position, int insertTarget,
                                 int insertSource, bool multiView) {
  const bool insert =
      insertTarget >= 0 && insertTarget < session_->workflow.size() &&
      session_->workflowLinks[insertTarget].contains(insertSource) &&
      session_->workflowInputs[insertTarget] == insertSource &&
      operatorDefinition(tool).output == "Image" && !typedInputTool(tool) &&
      (insertSource == -1 || insertSource >= 0 && insertSource < session_->workflow.size() &&
                                 outputType(session_->workflow[insertSource]) == "Image");
  EditGuard edit(*this, insert ? QStringLiteral("插入节点") : QStringLiteral("添加节点"));
  if (ui_->runQueue.active() || session_->workflow.size() >= 32) return;
  if (session_->workflowPositions.size() != session_->workflow.size() + 1) {
    session_->workflowPositions.clear();
    for (int i = 0; i <= session_->workflow.size(); ++i)
      session_->workflowPositions.append(QPointF(45 + i % 3 * 240, 65 + i / 3 * 140));
  }
  Parameters p;
  p.algorithm = tool;
  if (tool == Algorithm::ImageInput && multiView) p.options["inputMode"] = 1;
  if (sourceTool(tool)) {
    QString key = tool == Algorithm::SequenceInput ? "sequence" : "image";
    bool exists = false;
    for (const auto& node : session_->workflow)
      exists |= node.options.value("binding").toString() == key;
    for (const auto& image : session_->images)
      exists |= image.document.sourceInputs.contains(key);
    if (exists) {
      key = tool == Algorithm::ImageInput ? "right" : "sequence-1";
      for (const auto& node : session_->workflow)
        if (node.options.value("binding").toString() == key) {
          key = "input-" + imageId();
          break;
        }
      for (const auto& image : session_->images)
        if (image.document.sourceInputs.contains(key)) key = "input-" + imageId();
    }
    p.options["binding"] = key;
  }
  const int source = insert ? insertSource : ui_->workflowView->nearestSource(position, tool);
  if (insert) {
    position = QPointF(std::max(position.x() - WorkflowView::nodeSize().width() / 2,
                                session_->workflowPositions[source + 1].x() +
                                    WorkflowView::nodeSize().width() + 40),
                       position.y() - WorkflowView::nodeSize().height() / 2);
    const auto shift = std::max(0., position.x() + WorkflowView::nodeSize().width() + 40 -
                                        session_->workflowPositions[insertTarget + 1].x());
    for (int i = 0; i < session_->workflow.size(); ++i)
      if (i == insertTarget || workflowAncestors(session_->workflowLinks, i).contains(insertTarget))
        session_->workflowPositions[i + 1].rx() += shift;
  }
  const bool region = source >= 0 && outputType(session_->workflow[source]) == "Region";
  const int imageSource = typedInputTool(tool) ? -1
                          : region             ? session_->workflowInputs.value(source, -1)
                                               : source;
  if (tool == Algorithm::StereoRectify && source >= 0)
    p.options["multiView"] = multiViewInput(session_->workflow[source]) ? 1 : 0;
  session_->workflow.append(p);
  session_->workflowIds.append(imageId());
  session_->workflowAliases.append(QString());
  session_->workflowAliases = session_->nodeNames();
  session_->sharedRanges.append({});
  if (typedInputTool(tool) && source >= 0 &&
      acceptsData(tool, outputType(session_->workflow[source])))
    session_->sharedRanges.last().dataA = source;
  if (!typedInputTool(tool) && region) {
    session_->sharedRanges.last().scope = ScopeMode::Region;
    session_->sharedRanges.last().regionSource = source;
  }
  storeActive();
  for (auto& image : session_->images) {
    image.document.nodeSettings.resize(session_->workflow.size());
    image.document.rangeOverrides.resize(session_->workflow.size());
  }
  session_->document.nodeSettings.resize(session_->workflow.size());
  session_->document.rangeOverrides.resize(session_->workflow.size());
  session_->workflowInputs.append(imageSource);
  session_->workflowLinks.append(sourceTool(tool) || source < -1 ||
                                         typedInputTool(tool) &&
                                             session_->sharedRanges.last().dataA < 0 &&
                                             !(captureTool(tool) && source == -1)
                                     ? QVector<int>{}
                                     : QVector<int>{source});
  session_->workflowPositions.append(position);
  if (insert) {
    session_->workflowLinks[insertTarget].removeAll(insertSource);
    session_->workflowLinks[insertTarget].append(session_->workflow.size() - 1);
    session_->workflowInputs[insertTarget] = session_->workflow.size() - 1;
  }
  session_->selectedStep = session_->workflow.size() - 1;
  rememberTool(tool, multiViewInput(p));
  workflowChanged();
}

void MainWindow::removeWorkflowNode(int index) {
  EditGuard edit(*this, QStringLiteral("删除节点"));
  if (ui_->runQueue.active() || index < 0 || index >= session_->workflow.size()) return;
  session_->workflow.remove(index);
  session_->workflowIds.removeAt(index);
  session_->workflowAliases.removeAt(index);
  session_->sharedRanges.remove(index);
  storeActive();
  auto removeSettings = [index](Document& doc) {
    if (index < doc.nodeSettings.size()) doc.nodeSettings.remove(index);
    if (index < doc.rangeOverrides.size()) doc.rangeOverrides.remove(index);
    for (auto& s : doc.nodeSettings) {
      remapInputBindings(s, [index](int n) {
        return n == index ? -2 : n > index ? n - 1 : n;
      });
      for (int* v : {&s.dataA, &s.dataB, &s.calibrationSource}) {
        if (*v == index)
          *v = -2;
        else if (*v > index)
          --*v;
      }
      if (s.poseSource == index)
        s.poseSource = -2;
      else if (s.poseSource > index)
        --s.poseSource;
      if (s.regionSource == index)
        s.regionSource = -2;
      else if (s.regionSource > index)
        --s.regionSource;
    }
  };
  for (auto& s : session_->sharedRanges) {
    remapInputBindings(s, [index](int n) {
      return n == index ? -2 : n > index ? n - 1 : n;
    });
    for (int* v : {&s.dataA, &s.dataB, &s.calibrationSource}) {
      if (*v == index)
        *v = -2;
      else if (*v > index)
        --*v;
    }
    if (s.poseSource == index)
      s.poseSource = -2;
    else if (s.poseSource > index)
      --s.poseSource;
    if (s.regionSource == index)
      s.regionSource = -2;
    else if (s.regionSource > index)
      --s.regionSource;
  }
  for (auto& image : session_->images)
    removeSettings(image.document);
  removeSettings(session_->document);
  for (auto& image : session_->images) {
    image.workflowResult = {};
    image.result.nodeOutputs.clear();
  }
  session_->result.nodeOutputs.clear();
  if (session_->workflowOutput == index)
    session_->workflowOutput = -2;
  else if (session_->workflowOutput > index)
    --session_->workflowOutput;
  session_->workflowInputs.remove(index);
  session_->workflowLinks.remove(index);
  for (auto& sources : session_->workflowLinks) {
    sources.removeAll(index);
    for (int& source : sources)
      if (source > index) --source;
  }
  if (session_->workflowPositions.size() > index + 1) session_->workflowPositions.remove(index + 1);
  for (int& source : session_->workflowInputs) {
    if (source == index)
      source = -2;
    else if (source > index)
      --source;
  }
  session_->selectedStep = !session_->workflowMode && !session_->debugNodeId.isEmpty()
                               ? session_->workflowIds.indexOf(session_->debugNodeId)
                               : std::min(index, session_->workflow.size() - 1);
  if (!session_->workflowMode && !session_->debugNodeId.isEmpty() && session_->selectedStep < 0)
    session_->selectedStep = -3;
  workflowChanged();
}

void MainWindow::connectWorkflowNode(int target, int source) {
  EditGuard edit(*this, QStringLiteral("连接节点"));
  if (ui_->runQueue.active() || target < 0 || target >= session_->workflow.size()) return;
  if (!ui_->workflowView->canConnect(source, target)) {
    setOperatorStatus(QStringLiteral("连线无效"), "error",
                      QStringLiteral("连线不能形成循环或连接节点自身"));
    return;
  }
  if (!(source >= 0 && calibrationTool(session_->workflow[source].algorithm)) &&
      typedInputTool(session_->workflow[target].algorithm) &&
      !(captureTool(session_->workflow[target].algorithm) && source == -1)) {
    bindGeometryInput(target, source, false);
    return;
  }
  if (session_->workflowLinks[target].contains(source)) return;
  if (!confirmInputMerge(source, target)) return;
  session_->workflowLinks[target].append(source);
  const auto type = source < 0 ? QString("Image") : outputType(session_->workflow[source]);
  if (type == "Image") session_->workflowInputs[target] = source;
  if (type == "Region") {
    session_->sharedRanges[target].scope = ScopeMode::Region;
    session_->sharedRanges[target].regionSource = source;
    if (session_->document.rangeOverrides.value(target)) {
      session_->document.nodeSettings[target].scope = ScopeMode::Region;
      session_->document.nodeSettings[target].regionSource = source;
    }
  }
  if (type == "Match") {
    session_->sharedRanges[target].poseSource = source;
    session_->sharedRanges[target].poseReferenceSet = false;
  }
  session_->selectedStep = target;
  workflowChanged();
}

void MainWindow::disconnectWorkflowNode(int target, int source) {
  EditGuard edit(*this, QStringLiteral("删除连线"));
  if (ui_->runQueue.active() || target < 0 || target >= session_->workflow.size()) return;
  session_->workflowLinks[target].removeAll(source);
  auto clearData = [&](NodeSettings& v) {
    if (v.dataA == source) v.dataA = -2;
    if (v.dataB == source) v.dataB = -2;
  };
  clearData(session_->sharedRanges[target]);
  for (auto& image : session_->images)
    if (target < image.document.nodeSettings.size()) clearData(image.document.nodeSettings[target]);
  if (target < session_->document.nodeSettings.size())
    clearData(session_->document.nodeSettings[target]);
  session_->selectedStep = target;
  workflowChanged();
}

void MainWindow::rewireWorkflowConnection(int oldTarget, int oldSource, int target, int source,
                                          const QString& role) {
  EditGuard edit(*this, QStringLiteral("改接连线"));
  if (ui_->runQueue.active() || oldTarget < 0 || oldTarget >= session_->workflow.size() ||
      target < 0 || target >= session_->workflow.size() || source < -1 ||
      source >= session_->workflow.size() ||
      !session_->workflowLinks[oldTarget].contains(oldSource))
    return;
  if (oldTarget == target && oldSource == source) return;
  if (source >= 0 && role != "Dependency" && rangeForNode(oldTarget).inputs.contains(role)) {
    const auto choices =
        compatibleOutputs(session_->portParameters(source), session_->workflow[target], role);
    const auto prior = inputBinding(rangeForNode(oldTarget), role);
    QString key;
    for (const auto& port : choices)
      if (port.key == prior.output) key = port.key;
    if (key.isEmpty() && choices.size() == 1) key = choices.first().key;
    if (key.isEmpty() && !choices.isEmpty()) {
      QMenu menu(this);
      for (const auto& port : choices)
        menu.addAction(port.label)->setData(port.key);
      if (auto* chosen = menu.exec(QCursor::pos())) key = chosen->data().toString();
    }
    if (key.isEmpty()) return;
    auto links = session_->workflowLinks;
    bool otherBinding = false;
    const auto old = rangeForNode(oldTarget);
    for (const auto& port : inputPorts(session_->workflow[oldTarget]))
      if (port.key != role && inputBinding(old, port.key).node == oldSource) otherBinding = true;
    if (!otherBinding) links[oldTarget].removeAll(oldSource);
    if (!workflowAncestors(links, target).contains(source)) links[target].append(source);
    try {
      workflowOrder(WorkflowGraphView(session_->workflow, session_->workflowInputs, links), true);
    } catch (...) {
      return;
    }
    if (!confirmInputMerge(source, target)) return;
    auto apply = [&](QVector<NodeSettings>& settings) {
      if (settings.size() != session_->workflow.size()) return;
      setInputBinding(settings[oldTarget], role, {-2, prior.output});
      setInputBinding(settings[target], role, {source, key});
      if (role == "Region") settings[target].scope = ScopeMode::Region;
      if (role == "Match") settings[target].poseReferenceSet = false;
    };
    apply(session_->sharedRanges);
    apply(session_->document.nodeSettings);
    for (auto& item : session_->images)
      apply(item.document.nodeSettings);
    if (role == "Image") {
      session_->workflowInputs[oldTarget] = -2;
      session_->workflowInputs[target] = source;
    }
    session_->workflowLinks = links;
    session_->selectedStep = target;
    workflowChanged();
    return;
  }
  if (!confirmInputMerge(source, target)) return;
  const auto type = source < 0 ? QString("Image") : outputType(session_->workflow[source]);
  if (role == "ObjectA" || role == "ObjectB") {
    if (!typedInputTool(session_->workflow[target].algorithm) ||
        !acceptsData(session_->workflow[target].algorithm, type, role == "ObjectB"))
      return;
    auto links = session_->workflowLinks;
    const auto oldRange = rangeForNode(oldTarget);
    if ((role == "ObjectA" ? oldRange.dataB : oldRange.dataA) != oldSource)
      links[oldTarget].removeAll(oldSource);
    if (!links[target].contains(source)) links[target].append(source);
    try {
      workflowOrder(WorkflowGraphView(session_->workflow, session_->workflowInputs, links), true);
    } catch (...) {
      return;
    }
    auto clear = [&](NodeSettings& x) {
      auto& v = role == "ObjectA" ? x.dataA : x.dataB;
      if (v == oldSource) v = -2;
    };
    clear(session_->sharedRanges[oldTarget]);
    for (auto& image : session_->images)
      if (oldTarget < image.document.nodeSettings.size())
        clear(image.document.nodeSettings[oldTarget]);
    if (oldTarget < session_->document.nodeSettings.size())
      clear(session_->document.nodeSettings[oldTarget]);
    session_->workflowLinks = links;
    bindGeometryInput(target, source, role == "ObjectB");
    return;
  }
  if (role == "Calibration" &&
      (source < 0 || !calibrationLink(session_->workflow[source].algorithm,
                                      session_->workflow[target].algorithm)))
    return;
  if ((role != "Dependency" && role != type) || (role != "Dependency" && type == "XLD")) {
    setOperatorStatus(QStringLiteral("改接失败"), "error",
                      QStringLiteral("端口类型不匹配，已保留原连接"));
    return;
  }
  auto candidateInputs = session_->workflowInputs;
  auto candidateLinks = session_->workflowLinks;
  candidateLinks[oldTarget].removeAll(oldSource);
  if (!candidateLinks[target].contains(source)) candidateLinks[target].append(source);
  if (role == "Image") {
    if (candidateInputs[oldTarget] == oldSource)
      candidateInputs[oldTarget] = NodeIndex::Unconnected;
    candidateInputs[target] = source;
  }
  try {
    workflowOrder(WorkflowGraphView(session_->workflow, candidateInputs, candidateLinks), true);
  } catch (const std::exception& error) {
    setOperatorStatus(QStringLiteral("改接失败"), "error",
                      QString::fromUtf8(error.what()) + QStringLiteral("；已保留原连接"));
    return;
  }
  auto matches = [&](const NodeSettings& range) {
    return role == "Region"  ? range.scope == ScopeMode::Region && range.regionSource == oldSource
           : role == "Match" ? range.poseSource == oldSource
                             : false;
  };
  auto clear = [&](NodeSettings& range) {
    if (!matches(range)) return false;
    if (role == "Region")
      range.regionSource = -2;
    else {
      range.poseSource = -2;
      range.poseReferenceSet = false;
    }
    return true;
  };
  auto bind = [&](NodeSettings& range) {
    if (role == "Region") {
      range.scope = ScopeMode::Region;
      range.regionSource = source;
    } else if (role == "Match") {
      range.poseSource = source;
      range.poseReferenceSet = false;
    }
  };
  storeActive();
  const bool common = clear(session_->sharedRanges[oldTarget]);
  if (common || oldTarget != target) bind(session_->sharedRanges[target]);
  auto update = [&](Document& document) {
    if (document.nodeSettings.size() != session_->workflow.size()) return;
    const bool bound = clear(document.nodeSettings[oldTarget]);
    if (oldTarget == target && bound)
      bind(document.nodeSettings[target]);
    else if (oldTarget != target && document.rangeOverrides.value(target) &&
             &document == &session_->document)
      bind(document.nodeSettings[target]);
  };
  for (auto& image : session_->images)
    update(image.document);
  update(session_->document);
  session_->workflowLinks = std::move(candidateLinks);
  session_->workflowInputs = std::move(candidateInputs);
  session_->selectedStep = target;
  workflowChanged();
}

void MainWindow::selectWorkflowInput(int target, int source) {
  EditGuard edit(*this, QStringLiteral("选择图像来源"));
  if (ui_->runQueue.active() || target < 0 || target >= session_->workflow.size()) return;
  if (!workflowInputSources(session_->workflowLinks, target).contains(source) ||
      (source >= 0 && outputType(session_->workflow[source]) != "Image"))
    return;
  if (session_->workflowInputs[target] == source) return;
  session_->workflowInputs[target] = source;
  session_->sharedRanges[target].inputs.remove("Image");
  for (auto& item : session_->images)
    if (target < item.document.nodeSettings.size())
      item.document.nodeSettings[target].inputs.remove("Image");
  if (target < session_->document.nodeSettings.size())
    session_->document.nodeSettings[target].inputs.remove("Image");
  session_->selectedStep = target;
  workflowChanged();
}

void MainWindow::workflowChanged() {
  if (!session_->workflowMode && !session_->debugNodeId.isEmpty()) {
    session_->selectedStep = session_->workflowIds.indexOf(session_->debugNodeId);
    if (session_->selectedStep < 0) session_->selectedStep = -3;
  }
  stopExecution();
  storeActive();
  for (int i = 0; i < session_->workflow.size(); ++i) {
    const auto graph = session_->workflowGraph();
    const auto upstream = workflowImageSources(graph, i);
    if (!upstream.contains(session_->workflowInputs[i]))
      session_->workflowInputs[i] = upstream.size() == 1 ? upstream.first() : -2;
    auto checkData = [&](NodeSettings& setting) {
      if (!setting.inputs.isEmpty()) {
        for (const auto& slot : setting.inputs.keys())
          setInputBinding(setting, slot, setting.inputs.value(slot));
        return;
      }
      if (session_->workflow[i].algorithm == Algorithm::StereoRectify) {
        for (bool second : {false, true}) {
          auto& source = second ? setting.dataB : setting.dataA;
          const auto expected = !second && session_->workflow[i].options.value("multiView").toInt()
                                    ? QString("MultiView")
                                    : QString("Image");
          if (source >= 0 && source < session_->workflow.size() &&
              outputType(session_->workflow[source]) != expected)
            source = -2;
        }
      }
      if (setting.calibrationSource >= 0 &&
          (!session_->workflowLinks[i].contains(setting.calibrationSource) ||
           !calibrationLink(session_->workflow[setting.calibrationSource].algorithm,
                            session_->workflow[i].algorithm)))
        setting.calibrationSource = -2;
      for (bool second : {false, true}) {
        auto& index = second ? setting.dataB : setting.dataA;
        if (index >= 0 && (!workflowAncestors(session_->workflowLinks, i).contains(index) ||
                           !acceptsData(session_->workflow[i].algorithm,
                                        outputType(session_->workflow[index]), second)))
          index = -2;
      }
    };
    checkData(session_->sharedRanges[i]);
    for (auto& image : session_->images)
      if (i < image.document.nodeSettings.size()) checkData(image.document.nodeSettings[i]);
    if (i < session_->document.nodeSettings.size()) checkData(session_->document.nodeSettings[i]);
    const auto regions = workflowObjectSources(graph, i, "Region");
    auto checkRegion = [&](Document& doc) {
      if (i < doc.nodeSettings.size() && doc.nodeSettings[i].scope == ScopeMode::Region &&
          !regions.contains(doc.nodeSettings[i].regionSource))
        doc.nodeSettings[i].regionSource = -2;
    };
    auto& shared = session_->sharedRanges[i];
    if (shared.scope == ScopeMode::Region && !regions.contains(shared.regionSource))
      shared.regionSource = -2;
    const auto poses = workflowObjectSources(graph, i, "Match");
    if (shared.poseSource != -1 && !poses.contains(shared.poseSource)) shared.poseSource = -2;
    checkRegion(session_->document);
    for (auto& image : session_->images)
      checkRegion(image.document);
  }
  for (auto& image : session_->images) {
    ++image.version;
  }
  if (session_->nodeContext() && session_->selectedStep >= 0 &&
      session_->selectedStep < session_->workflow.size()) {
    session_->document.parameters = session_->workflow[session_->selectedStep];
    syncParameters();
  }
  refreshWorkflow();
  setDirty(true);
  refreshFilm();
  schedulePreview();
  updateActions();
}

void MainWindow::refreshInputChoices() {
  const QSignalBlocker block(ui_->nodeInput);
  ui_->nodeInput->clear();
  ui_->nodeInput->setVisible(true);
  if (!session_->nodeContext()) {
    ui_->nodeInput->addItem(QStringLiteral("原始图像"), -1);
    ui_->nodeInput->setEnabled(false);
    ui_->parameterPanel->operatorTitleLabel()->setToolTip(
        QStringLiteral("工作台 · 独立试验；不修改工作流中的同类型节点"));
    syncNodeSettings();
    return;
  }
  ui_->nodeInput->setEnabled(!ui_->runQueue.active());
  if (session_->selectedStep < 0 || session_->selectedStep >= session_->workflow.size()) return;
  const auto names = session_->nodeNames();
  if (sourceTool(session_->workflow[session_->selectedStep].algorithm) ||
      captureTool(session_->workflow[session_->selectedStep].algorithm)) {
    ui_->nodeInput->hide();
    ui_->parameterPanel->operatorTitleLabel()->setText(names[session_->selectedStep]);
    syncNodeSettings();
    return;
  }
  const auto upstream = workflowInputSources(session_->workflowLinks, session_->selectedStep);
  if (upstream.isEmpty()) ui_->nodeInput->addItem(QStringLiteral("输入 · 请先连线上游"), -2);
  for (int source : upstream) {
    if (source >= 0 && outputType(session_->workflow[source]) != "Image") continue;
    ui_->nodeInput->addItem(
        QStringLiteral("输入 · ") +
            (source < 0 ? QStringLiteral("原始图像") : names[source] + QStringLiteral(" → 图像")),
        source);
  }
  int current = session_->workflowInputs.value(session_->selectedStep, -2);
  if (current == -2 && ui_->nodeInput->count() == 1 && ui_->nodeInput->itemData(0).toInt() >= -1)
    current = ui_->nodeInput->itemData(0).toInt();
  if (ui_->nodeInput->findData(current) < 0) {
    ui_->nodeInput->addItem(QStringLiteral("请选择图像来源"), -2);
    current = -2;
  }
  showSourceSelection(ui_->nodeInput, current, -2);
  fillNamedInput(ui_->nodeInput, session_->selectedStep, "Image");
  ui_->parameterPanel->operatorTitleLabel()->setText(names[session_->selectedStep]);
  ui_->parameterPanel->operatorTitleLabel()->setToolTip(
      QStringLiteral("工作流节点 · %1").arg(names[session_->selectedStep]));
  syncNodeSettings();
}

void MainWindow::refreshProperties() {
  if (!session_->document.hasImage()) {
    ui_->imageInfo->setText(QStringLiteral("未加载图像"));
    ui_->parameterPanel->parameterInputLabel()->setText(QStringLiteral("输入：未加载图像"));
    ui_->roiInfo->clear();
    return;
  }
  const auto* model = trainingView() ? session_->currentModel() : nullptr;
  const bool reference = model && model->referenceImage.CountObj();
  const bool outputVisible = activeImageView()->layerVisible(ImageView::Layer::Processed);
  const auto& image =
      reference ? model->referenceImage
      : session_->nodeContext() && outputVisible && ui_->nodeProcessedImage.CountObj()
          ? ui_->nodeProcessedImage
      : session_->nodeContext() && ui_->nodeInputImage.CountObj() ? ui_->nodeInputImage
      : !session_->nodeContext() && outputVisible && session_->result.outputImage.CountObj()
          ? session_->result.outputImage
          : session_->document.image;
  const QSize size(int(image.Width()), int(image.Height()));
  const auto mapping =
      !reference ? (image.Type() == mv::MvPixelType::UInt8
                        ? QStringLiteral("原始 byte 显示")
                        : QStringLiteral("%1 显示映射").arg(pixelTypeText(image.Type())))
      : image.Type() == mv::MvPixelType::UInt8
          ? QStringLiteral("原始 byte 显示 · 模板参考")
          : QStringLiteral("%1 显示映射 · 模板参考").arg(pixelTypeText(image.Type()));
  ui_->imageInfo->setText(QStringLiteral("%1 × %2 · %3 通道 · %4")
                              .arg(size.width())
                              .arg(size.height())
                              .arg(image.Channels())
                              .arg(mapping));
  syncNodeSettings();
  const int source = session_->nodeContext() && session_->selectedStep >= 0
                         ? session_->workflowInputs.value(session_->selectedStep, -2)
                         : -1;
  const QString input =
      source == -2 ? QStringLiteral("未连接")
      : source < 0 ? QFileInfo(session_->document.imagePath).fileName()
                   : QStringLiteral("%1 %2 · 图像输出")
                         .arg(source + 1)
                         .arg(operatorDefinition(session_->workflow[source].algorithm).name);
  ui_->parameterPanel->parameterInputLabel()->setText(
      QStringLiteral("输入：%1\n范围：%2").arg(input, roiText(session_->document.roi)));
}

}  // namespace workbench
