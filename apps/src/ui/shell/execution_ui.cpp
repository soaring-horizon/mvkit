// Copyright 2026 MVKit contributors
// SPDX-License-Identifier: Apache-2.0
#include "ui/shell/main_window.hpp"

#include <QAction>
#include <QApplication>
#include <QComboBox>
#include <QDateTime>
#include <QLabel>
#include <QMenu>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QScopedValueRollback>
#include <QSignalBlocker>
#include <QSplitter>
#include <QStackedWidget>
#include <QStyle>
#include <QTabBar>
#include <QTabWidget>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QTimer>
#include <QToolButton>
#include <algorithm>
#include <stdexcept>

#include "model/input_data.hpp"
#include "model/spatial_data.hpp"
#include "model/workflow_ports.hpp"
#include "operators/operator_registry.hpp"
#include "operators/range_model.hpp"
#include "runtime/run_snapshot.hpp"
#include "ui/shell/shell_state.hpp"
#include "ui/style/appearance.hpp"
#include "ui/views/image_view.hpp"
#include "ui/views/model_view.hpp"
#include "ui/views/workflow_view.hpp"
#include "ui/widgets/basic_parameter_panel.hpp"

namespace workbench {
namespace {
using BatchItem = RunItem;

void cell(QTableWidget* t, int r, int c, const QString& value) {
  t->setItem(r, c, new QTableWidgetItem(value));
}

void showCalibrationDetails(QTableWidget* table, const Result& result, bool marks) {
  const QSignalBlocker block(table);
  table->setSortingEnabled(false);
  table->clearContents();
  table->setColumnCount(3);
  table->setHorizontalHeaderLabels(
      marks ? QStringList{QStringLiteral("姿态与设备"), QStringLiteral("标记编号"),
                          QStringLiteral("残差 / px")}
            : QStringList{QStringLiteral("姿态与设备"), QStringLiteral("RMS / px"),
                          QStringLiteral("标记点数")});
  QVector<int> indices;
  for (int i = 0; i < result.objects.size(); ++i) {
    const auto& object = result.objects[i];
    if (marks ? object.type == "Point" : object.values.contains("points")) indices.append(i);
  }
  table->setRowCount(indices.size());
  for (int row = 0; row < indices.size(); ++row) {
    const auto& object = result.objects[indices[row]];
    const QString name =
        marks ? QStringLiteral("姿态 %1 · 相机 %2")
                    .arg(int(object.values.value("viewIndex")) + 1, 2, 10, QChar('0'))
                    .arg(int(object.values.value("cameraIndex")) + 1)
              : object.label;
    cell(table, row, 0, name);
    table->item(row, 0)->setData(Qt::UserRole, indices[row]);
    for (int col : {1, 2})
      table->setItem(row, col, new QTableWidgetItem);
    table->item(row, 1)->setData(Qt::DisplayRole, object.measure);
    table->item(row, 2)->setData(Qt::DisplayRole,
                                 object.values.value(marks ? "residual" : "points"));
  }
  table->setSortingEnabled(true);
  table->clearSelection();
}

}  // namespace

void MainWindow::connectExecutionSignals() {
  connect(ui_->autoPreview, &QTimer::timeout, this, [this] {
    if (ui_->runQueue.active() || !session_->document.hasImage()) return;
    if (ui_->execution.busy()) ui_->execution.cancel();
    startExecution(-1);
  });
  connect(&ui_->execution, &ExecutionService::completed, this,
          [this](quint64 revision, const Result& result) {
            Q_UNUSED(revision);
            ui_->progress->hide();
            int owner = -1;
            for (int i = 0; i < session_->images.size(); ++i)
              if (session_->images[i].id == ui_->pendingImage &&
                  (ui_->pendingWorkflow ? session_->images[i].version
                                        : session_->images[i].baseVersion) == ui_->pendingVersion)
                owner = i;
            if (owner < 0) {
              log(QStringLiteral("忽略过期任务：所属图像已移除或配置已更改。"));
              ui_->taskStatus->setText(QStringLiteral("结果已作废"));
            } else if (!result.error.isEmpty()) {
              applyTrainedModels(result);
              // Preserve successful branches and expose failed/blocked nodes.
              if (!result.nodeOutputs.isEmpty()) {
                session_->images[owner].workflowResult = result;
                session_->images[owner].workflowResultVersion = session_->images[owner].version;
                if (owner == session_->activeImage) {
                  showResult(result);
                  emit resultApplied();
                }
              } else if (owner == session_->activeImage) {
                // Root/input failures may have no node outputs; still replace the
                // public/current result instead of leaving a successful stale one.
                showResult(result);
                emit resultApplied();
              }
              ui_->taskStatus->setText(QStringLiteral("执行失败"));
              session_->lastError = result.error;
              log(QStringLiteral("算法执行：") + result.error);
              setOperatorStatus(QStringLiteral("报错"), "error", result.error);
              setResultState(QStringLiteral("执行失败"), "error");
            } else {
              applyTrainedModels(result);
              if (!ui_->pendingWorkflow) {
                session_->images[owner].result = result;
                session_->images[owner].resultVersion = session_->images[owner].baseVersion;
              }
              if (!result.nodeOutputs.isEmpty()) {
                session_->images[owner].workflowResult = result;
                session_->images[owner].workflowResultVersion = session_->images[owner].version;
              }
              if (owner == session_->activeImage) {
                showResult(result);
                emit resultApplied();
              }
              setOperatorStatus(QStringLiteral("执行成功"), "ok");
              log(QStringLiteral("%1 · %2 个对象 · %3 ms")
                      .arg(result.pipeline)
                      .arg(result.objects.size())
                      .arg(result.algorithmMs, 0, 'f', 2));
            }
            if (owner >= 0) {
              auto& entry = session_->images[owner];
              entry.deliveryResult = result;
              entry.deliveryUtc = QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs);
              entry.deliveryWorkflow = ui_->pendingWorkflow;
              entry.deliveryVersion = ui_->pendingVersion;
              entry.deliveryProvenance = ui_->pendingProvenance;
            }
            if (owner >= 0)
              session_->images[owner].batchState =
                  result.error.isEmpty() ? SampleRunState::Succeeded : SampleRunState::Failed;
            if (ui_->runQueue.active()) {
              if (ui_->runQueue.advance(ui_->pendingQueueGeneration, !result.error.isEmpty()))
                startNextImage();
            } else {
              refreshFilm();
              updateActions();
            }
          });
  connect(
      &ui_->execution, &ExecutionService::nodeStarted, this, [this](quint64 revision, int node) {
        if (revision != session_->revision || !ui_->pendingWorkflow) return;
        ui_->workflowView->setRunning(node);
        setOperatorStatus(QStringLiteral("正在运行"), "running", session_->nodeNames().value(node));
      });
}

void MainWindow::parametersChanged() {
  parametersChangedFrom(sender());
}

void MainWindow::parametersChangedFrom(QObject* sourceWidget) {
  if (session_->syncing) return;
  QObject* source = sourceWidget ? sourceWidget : sender();
  const bool scaleChanged = ui_->parameterPanel->isScaleControl(source);
  EditGuard edit(*this, QStringLiteral("修改参数"),
                 editMergeKey(source ? source->objectName() : QString("parameters")));
  auto& p = session_->document.parameters;
  ui_->parameterPanel->writeToParameters(p, scaleChanged, ui_->geometryFields);
  if (session_->nodeContext() && session_->selectedStep < 0) {
    updateActions();
    return;
  }
  if (session_->nodeContext() && session_->selectedStep >= 0 &&
      session_->selectedStep < session_->workflow.size()) {
    if (sourceTool(p.algorithm) &&
        outputType(session_->workflow[session_->selectedStep]) != outputType(p)) {
      const auto oldName = operatorDefinition(p.algorithm).name;
      if (session_->workflowAliases.value(session_->selectedStep) == oldName ||
          session_->workflowAliases.value(session_->selectedStep) == QStringLiteral("多视输入")) {
        session_->workflowAliases[session_->selectedStep] = QString();
      }
    }
    const bool captureModeChanged =
        p.algorithm == Algorithm::StereoRectify &&
        session_->workflow[session_->selectedStep].options.value("multiView").toInt() !=
            p.options.value("multiView").toInt();
    session_->workflow[session_->selectedStep] = p;
    if (captureModeChanged) {
      workflowChanged();
      updateParameterGuidance();
      return;
    }
    session_->workflowAliases = session_->nodeNames();
    for (auto& image : session_->images)
      ++image.version;
    refreshWorkflow();
  }
  if (!session_->nodeContext()) {
    session_->document.roi = session_->effectiveRange().scope == ScopeMode::Manual
                                 ? session_->effectiveRange().roi
                                 : Roi{};
  }
  invalidate();
  setDirty(true);
  if (scaleChanged) syncNodeSettings();
  if (!session_->nodeContext()) updateRangeView();
  syncGeometryUi();
  updateParameterGuidance();
  updateActions();
}

void MainWindow::syncParameters() {
  {
    const QScopedValueRollback<bool> guard(session_->syncing, true);
    ui_->parameterPanel->syncFromParameters(session_->document.parameters);
  }
  syncGeometryUi();
  updateParameterGuidance();
  refreshProperties();
}

void MainWindow::invalidate() {
  ++session_->revision;
  if (std::any_of(session_->workflow.begin(), session_->workflow.end(), [](const Parameters& p) {
        return calibrationTool(p.algorithm);
      })) {
    for (auto& image : session_->images) {
      ++image.version;
      image.workflowResult = {};
      image.workflowResultVersion = 0;
    }
    session_->result = {};
  }
  if (!session_->nodeContext()) {
    session_->result = {};
    ui_->view->setResults({});
    ui_->view->setResultImage({});
  }
  if (session_->activeImage >= 0) {
    if (session_->nodeContext())
      ++session_->images[session_->activeImage].version;
    else
      ++session_->images[session_->activeImage].baseVersion;
    session_->images[session_->activeImage].document = session_->document;
    if (session_->nodeContext())
      session_->images[session_->activeImage].document.parameters = session_->workbenchParameters;
  }
  ui_->summary->setText(session_->result.objects.isEmpty() && session_->result.preview.isNull()
                            ? QStringLiteral("尚未运行")
                        : session_->nodeContext() ? QStringLiteral("等待重新计算")
                                                  : QStringLiteral("参数已更改 · 显示上次快照"));
  ui_->taskStatus->setText(ui_->execution.busy() ? QStringLiteral("计算中 · 配置已变化")
                                                 : QStringLiteral("待运行"));
  setResultState(QStringLiteral("配置已更改"), "stale");
  refreshExecutionTiming(true);
  if (session_->nodeContext()) refreshNodeOutput();
  refreshProperties();
  refreshFilm();
  schedulePreview();
  updateActions();
}

bool MainWindow::busy() const {
  return ui_->loading || ui_->closeAfterLoading || ui_->execution.busy() ||
         ui_->runQueue.active() || ui_->autoPreview->isActive();
}

void MainWindow::schedulePreview() {
  // Calibration is a dataset solve. Parameter/sample selection edits invalidate
  // its model, but only an explicit run starts the expensive aggregate job.
  if (session_->nodeContext()) {
    const auto group = session_->inputGroupNodes();
    for (int i = 0; i < session_->workflow.size(); ++i)
      if (calibrationTool(session_->workflow[i].algorithm) &&
          (session_->activeInputNode() < 0 || group.contains(i)))
        return;
  }
  if (session_->activeInputNode() < 0 &&
      std::any_of(session_->workflow.begin(), session_->workflow.end(), [](const Parameters& p) {
        return sourceTool(p.algorithm);
      }))
    return;
  if (session_->activeInputNode() >= 0 &&
      !session_->trackSamples(true).contains(session_->activeImage))
    return;
  if ((ui_->autoPreviewAction && !ui_->autoPreviewAction->isChecked()) || ui_->runQueue.active() ||
      !session_->document.hasImage() ||
      (session_->nodeContext() &&
       (session_->workflow.isEmpty() || !session_->workflowMode && session_->selectedStep < 0)))
    return;
  ui_->autoPreview->start();
  ui_->taskStatus->setText(QStringLiteral("更新预览…"));
}

bool MainWindow::run() {
  if (ui_->loading || ui_->runQueue.active()) return false;
  ui_->autoPreview->stop();
  return startExecution(-1);
}

bool MainWindow::startExecution(int throughStep) {
  if (session_->activeInputNode() < 0 &&
      std::any_of(session_->workflow.begin(), session_->workflow.end(), [](const Parameters& p) {
        return sourceTool(p.algorithm);
      }))
    return false;
  if (session_->activeInputNode() >= 0 &&
      !session_->trackSamples(true).contains(session_->activeImage))
    return false;
  if (ui_->loading || ui_->closeAfterLoading || ui_->execution.busy() || ui_->runQueue.active())
    return false;
  if (session_->nodeContext() && !session_->workflowMode &&
      (session_->selectedStep < 0 || session_->selectedStep >= session_->workflow.size()))
    return guard(
        QStringLiteral("节点调试"),
        [] {
          throw std::runtime_error("节点已删除，请重新选择流程节点");
        },
        true);
  auto snapshot = session_->document;
  snapshot.runWorkflow = session_->nodeContext();
  snapshot.workflowTarget =
      !session_->workflowMode && session_->nodeContext() ? session_->selectedStep : -1;
  Q_UNUSED(throughStep);
  snapshot.workflow = session_->workflow;
  snapshot.workflowInputs = session_->workflowInputs;
  snapshot.workflowLinks = session_->workflowLinks;
  snapshot.workflowOutput =
      session_->activeInputNode() >= 0 ? session_->inputGroupTarget() : session_->workflowOutput;
  if (session_->activeInputNode() >= 0) snapshot.workflowScope = session_->inputGroupNodes();
  session_->prepareSnapshot(snapshot);
  storeActive();
  return launchSnapshot(std::move(snapshot), session_->activeImage);
}

namespace {
void validateSnapshot(const Document& snapshot) {
  if (!snapshot.hasImage()) throw std::runtime_error("请先打开图像");
  validateRoi(snapshot.roi, snapshot.preview.width(), snapshot.preview.height());
  const auto validateTemplate = [&](const Parameters& p) {
    if ((p.algorithm == Algorithm::ShapeMatch || p.algorithm == Algorithm::NccMatch) &&
        p.templatePath.isEmpty() && snapshot.roi.kind == RoiKind::None)
      throw std::runtime_error("请选择模板图像，或绘制模板 ROI");
  };
  if (!snapshot.runWorkflow && !snapshot.modelsRequired) validateTemplate(snapshot.parameters);
  if (!snapshot.runWorkflow)
    snapshot.parameters.validate();
  else {
    if (snapshot.workflow.isEmpty()) throw std::runtime_error("流程没有处理节点");
    workflowOrder(snapshot, true);
  }
}
}  // namespace

bool MainWindow::launchSnapshot(Document snapshot, int owner) {
  refreshExecutionTiming(true);
  return guard(
      QStringLiteral("运行"),
      [&] {
        ui_->pendingOperator =
            snapshot.runWorkflow
                ? snapshot.workflowTarget >= 0
                      ? QStringLiteral("节点调试 · %1")
                            .arg(session_->nodeNames().value(snapshot.workflowTarget))
                      : QStringLiteral("流程")
                : operatorDefinition(snapshot.parameters.algorithm).name;
        validateSnapshot(snapshot);
        if (owner < 0 || owner >= session_->images.size())
          throw std::runtime_error("图像资源已移除");
        ui_->pendingImage = session_->images[owner].id;
        ui_->pendingWorkflow = snapshot.runWorkflow;
        ui_->pendingVersion = ui_->pendingWorkflow ? session_->images[owner].version
                                                   : session_->images[owner].baseVersion;
        if (snapshot.runWorkflow) {
          session_->images[owner].workflowResult = {};
          ui_->workflowView->resetExecution();
          if (owner == session_->activeImage) refreshNodeOutput();
        }
        session_->images[owner].deliveryUtc.clear();
        const auto frozen = freezeRunSnapshot(snapshot, ui_->pendingImage, ui_->pendingVersion);
        ui_->pendingProvenance = frozen.provenance;
        ui_->pendingQueueGeneration = ui_->runQueue.generation();
        if (!ui_->execution.start(*frozen.document, session_->revision,
                                  ui_->batchCalibrationDirectory))
          throw std::runtime_error("计算任务尚未结束");
        if (snapshot.runWorkflow)
          for (const auto& step : snapshot.workflow)
            rememberTool(step.algorithm, multiViewInput(step));
        else
          rememberTool(snapshot.parameters.algorithm, multiViewInput(snapshot.parameters));
        ui_->progress->setRange(ui_->runQueue.active() ? 0 : 0,
                                ui_->runQueue.active() ? ui_->runQueue.items().size() : 0);
        ui_->progress->setValue(ui_->runQueue.index());
        ui_->progress->show();
        session_->images[owner].batchState = SampleRunState::Running;
        setResultState(QStringLiteral("运行中"), "running");
        setOperatorStatus(QStringLiteral("正在运行"), "running");
        ui_->taskStatus->setText(ui_->runQueue.active() ? QStringLiteral("运行 %1 / %2")
                                                              .arg(ui_->runQueue.index() + 1)
                                                              .arg(ui_->runQueue.items().size())
                                                        : QStringLiteral("计算当前数据…"));
        refreshFilm();
        updateActions();
      },
      true);
}

bool MainWindow::runSelected() {
  return beginBatch(false);
}

bool MainWindow::runNext() {
  return beginBatch(true);
}

bool MainWindow::beginBatch(bool single) {
  if (ui_->loading || ui_->closeAfterLoading || ui_->execution.busy() || ui_->runQueue.active())
    return false;
  ui_->autoPreview->stop();
  storeActive();
  ui_->pendingOperator = session_->nodeContext()
                             ? QStringLiteral("流程")
                             : operatorDefinition(session_->document.parameters.algorithm).name;
  return guard(
      QStringLiteral("运行所选"),
      [&] {
        QStringList selected;
        for (int row : session_->trackSamples(true))
          if (session_->images[row].checked) selected << session_->images[row].id;
        const auto planned = planRunSamples(selected, ui_->lastSingleImage, single);
        const QSet<QString> wanted(planned.begin(), planned.end());
        QVector<BatchItem> items;
        for (const auto& image : session_->images)
          if (wanted.contains(image.id)) {
            auto snapshot = image.document;
            snapshot.parameters = session_->nodeContext() ? session_->workbenchParameters
                                                          : session_->document.parameters;
            snapshot.runWorkflow = session_->nodeContext();
            snapshot.workflowTarget =
                !session_->workflowMode && session_->nodeContext() ? session_->selectedStep : -1;
            snapshot.workflow = session_->workflow;
            snapshot.workflowInputs = session_->workflowInputs;
            snapshot.workflowLinks = session_->workflowLinks;
            snapshot.workflowOutput = session_->activeInputNode() >= 0
                                          ? session_->inputGroupTarget()
                                          : session_->workflowOutput;
            if (session_->activeInputNode() >= 0)
              snapshot.workflowScope = session_->inputGroupNodes();
            session_->prepareSnapshot(snapshot);
            items.append({image.id, std::move(snapshot)});
          }
        if (single)
          ui_->lastSingleImage = items.first().id;
        else
          ui_->lastSingleImage.clear();
        if (items.size() > 1 && !items.first().snapshot.calibrationInputs.isEmpty()) {
          ui_->batchCalibrationDirectory = std::make_shared<QTemporaryDir>();
          if (ui_->batchCalibrationDirectory->isValid())
            for (auto& item : items)
              item.snapshot.batchCalibrationDirectory = ui_->batchCalibrationDirectory->path();
        }
        ui_->runQueue.begin(std::move(items));
        for (auto& image : session_->images)
          image.batchState =
              wanted.contains(image.id) ? SampleRunState::Queued : SampleRunState::Idle;
        startNextImage();
      },
      true);
}

void MainWindow::startNextImage() {
  while (ui_->runQueue.index() < ui_->runQueue.items().size()) {
    const auto item = ui_->runQueue.items()[ui_->runQueue.index()];
    int owner = -1;
    for (int i = 0; i < session_->images.size(); ++i)
      if (session_->images[i].id == item.id) owner = i;
    if (owner >= 0) {
      if (!item.snapshot.runWorkflow)
        session_->images[owner].document.parameters = item.snapshot.parameters;
      if (item.snapshot.runWorkflow)
        ++session_->images[owner].version;
      else
        ++session_->images[owner].baseVersion;
      {
        const QScopedValueRollback<bool> guard(ui_->batchSwitch, true);
        activateImage(owner);
      }
      if (launchSnapshot(item.snapshot, owner)) return;
      session_->images[owner].batchState = SampleRunState::Failed;
    }
    ui_->runQueue.advance(ui_->runQueue.generation(), true);
  }
  const int count = ui_->runQueue.items().size();
  QMap<QString, int> verdicts;
  for (const auto& item : ui_->runQueue.items())
    for (const auto& image : session_->images)
      if (item.id == image.id) {
        DeliveryRecord r;
        r.utc = image.deliveryUtc;
        r.result = image.deliveryResult;
        r.current =
            !r.utc.isEmpty() &&
            image.deliveryVersion == (image.deliveryWorkflow ? image.version : image.baseVersion);
        ++verdicts[deliveryState(r)];
        break;
      }
  bool hasJudgement = false;
  for (const auto& item : ui_->runQueue.items()) {
    const auto& d = item.snapshot;
    if (!d.runWorkflow)
      hasJudgement |= d.parameters.algorithm == Algorithm::Judge;
    else {
      auto scope = d.workflowScope;
      if (d.workflowTarget >= 0) {
        scope = workflowAncestors(workflowConnections(d), d.workflowTarget);
        scope.append(d.workflowTarget);
      }
      for (int i = 0; i < d.workflow.size(); ++i)
        if ((scope.isEmpty() || scope.contains(i)) && d.workflow[i].algorithm == Algorithm::Judge)
          hasJudgement = true;
    }
  }
  ui_->runQueue.complete();
  ui_->batchCalibrationDirectory.reset();
  refreshInputChoices();
  syncGeometryUi();
  ui_->progress->hide();
  ui_->view->setRoiEditingEnabled(true);
  ui_->view->setTool(ImageView::Tool::Select);
  const int input = session_->activeInputNode();
  const bool groups =
      input >= 0 && (multiViewInput(session_->workflow[input]) ||
                     session_->workflow[input].algorithm == Algorithm::SequenceInput);
  QString status = QStringLiteral("运行完成 · %1/%2 %3执行成功")
                       .arg(count - ui_->runQueue.errors())
                       .arg(count)
                       .arg(groups ? QStringLiteral("组") : QStringLiteral("项"));
  if (ui_->runQueue.errors()) status += QStringLiteral(" · %1 失败").arg(ui_->runQueue.errors());
  if (hasJudgement)
    status += QStringLiteral(" · OK %1 / NG %2 / 未判定 %3")
                  .arg(verdicts["OK"])
                  .arg(verdicts["NG"])
                  .arg(verdicts[QStringLiteral("未判定")]);
  ui_->taskStatus->setText(status);
  log(ui_->taskStatus->text());
  refreshFilm();
  updateActions();
}

bool MainWindow::loadModel(const QString& path) {
  return guard(QStringLiteral("导入三维模型"), [&] {
    if (!session_->document.captureId.isEmpty())
      throw std::runtime_error("当前双目视图由节点输出驱动，请在普通单图工程中浏览独立点云模型");
    (session_->workflowMode && ui_->nodeModelView ? ui_->nodeModelView : ui_->modelView)
        ->load(path);
    ui_->view3d->setChecked(true);
    updateViews();
  });
}

void MainWindow::updateViews() {
  if (!ui_->view2d->isChecked() && !ui_->view3d->isChecked()) {
    auto* action = qobject_cast<QAction*>(sender());
    (action == ui_->view2d ? ui_->view3d : ui_->view2d)->setChecked(true);
  }
  ui_->imagePane->setVisible(session_->workflowMode || ui_->view2d->isChecked());
  ui_->canvasHeader->setVisible(session_->workflowMode);
  ui_->modelView->setVisible(!session_->workflowMode && ui_->view3d->isChecked());
  if (ui_->nodeModelView) {
    ui_->nodeModelView->setVisible(session_->workflowMode && ui_->view3d->isChecked());
    ui_->nodeView->setVisible(ui_->view2d->isChecked());
  }
  syncViewTools();
}

void MainWindow::showResult(const Result& result) {
  ui_->view->setPixelText(QStringLiteral("Row — · Col —"));
  session_->result = result;
  ui_->view->setResults(result.objects);
  ui_->view->setResultImage(result.preview, imageDomainPath(result.outputImage));
  ui_->view->setLayerVisible(ImageView::Layer::Processed, !result.preview.isNull());
  if (session_->nodeContext())
    refreshNodeOutput();
  else {
    inspectResult(result);
    refreshSpatialView(result.spatial);
  }
}

void MainWindow::inspectResult(const Result& result) {
  ui_->inspectedResult = result;
  const QSignalBlocker selectionBlock(ui_->results);
  ui_->results->setSortingEnabled(false);
  const bool perTarget = !result.instances.isEmpty();
  const bool imageOnly = !result.preview.isNull() && result.objects.isEmpty();
  const bool calibration = !perTarget && !result.calibrationResult.isEmpty() &&
                           !result.objects.isEmpty() &&
                           result.objects.first().values.contains("views");
  ui_->calibrationDetails->setVisible(calibration);
  const bool marks = calibration && ui_->calibrationDetails->currentIndex() == 1;
  const bool scalarRows =
      result.spatial && !result.objects.isEmpty() &&
      std::all_of(result.objects.begin(), result.objects.end(), [](const ResultObject& object) {
        return object.type == "Value" || object.type == "Plane3D";
      });
  ui_->results->setColumnCount(perTarget ? 4 : 3);
  ui_->results->clearContents();
  ui_->results->setRowCount(calibration ? 0 : imageOnly ? 1 : result.objects.size());
  ui_->results->setHorizontalHeaderLabels(
      {QStringLiteral("对象"), QStringLiteral("类型"),
       result.measureName.isEmpty() ? QStringLiteral("测量值") : result.measureName});
  if (scalarRows)
    ui_->results->setHorizontalHeaderLabels(
        {QStringLiteral("名称"), QStringLiteral("单位"), QStringLiteral("数值")});
  for (int i = 0; !imageOnly && !calibration && i < result.objects.size(); ++i) {
    const auto& o = result.objects[i];
    auto* number = new QTableWidgetItem;
    number->setData(Qt::DisplayRole, scalarRows ? QVariant(o.label) : QVariant(i + 1));
    number->setData(Qt::UserRole, i);
    ui_->results->setItem(i, 0, number);
    cell(ui_->results, i, 1,
         scalarRows ? o.unit
                    : o.type + (o.verdict >= 0 ? (o.verdict ? " · OK" : " · NG") : QString()));
    if (o.verdict >= 0)
      ui_->results->item(i, 1)->setForeground(QColor(o.verdict ? "#399780" : "#cb6666"));
    auto* measure = new QTableWidgetItem;
    measure->setData(Qt::DisplayRole, o.measure);
    measure->setData(Qt::UserRole, i);
    ui_->results->setItem(i, 2, measure);
    if (perTarget) {
      cell(ui_->results, i, 3, QString::number(o.instance));
      ui_->results->item(i, 3)->setData(Qt::DisplayRole, o.instance);
    }
  }
  if (calibration) showCalibrationDetails(ui_->results, result, marks);
  if (imageOnly) {
    cell(ui_->results, 0, 0, QStringLiteral("结果图"));
    ui_->results->item(0, 0)->setData(Qt::UserRole, -1);
    cell(ui_->results, 0, 1, "Image");
    cell(ui_->results, 0, 2,
         QStringLiteral("%1 × %2").arg(result.preview.width()).arg(result.preview.height()));
    ui_->results->setHorizontalHeaderLabels(
        {QStringLiteral("名称"), QStringLiteral("类型"), QStringLiteral("尺寸 / px")});
  }
  if (perTarget) {
    ui_->results->setHorizontalHeaderItem(3, new QTableWidgetItem(QStringLiteral("目标")));
    for (const auto& target : result.instances) {
      if (target.state == NodeState::Success) {
        continue;
      }
      const int row = ui_->results->rowCount();
      ui_->results->insertRow(row);
      cell(ui_->results, row, 0, QStringLiteral("—"));
      ui_->results->item(row, 0)->setData(Qt::UserRole, -1);
      cell(ui_->results, row, 1,
           target.state == NodeState::Blocked ? QStringLiteral("受阻") : QStringLiteral("报错"));
      cell(ui_->results, row, 2, target.error);
      cell(ui_->results, row, 3, QString::number(target.index));
      ui_->results->item(row, 3)->setData(Qt::DisplayRole, target.index);
      ui_->results->item(row, 2)->setToolTip(target.error);
    }
  }
  ui_->results->setSortingEnabled(true);
  ui_->results->clearSelection();
  const bool present = !result.pipeline.isEmpty();
  setResultState(!result.error.isEmpty() ? QStringLiteral("执行失败")
                 : present               ? QStringLiteral("执行完成")
                                         : QStringLiteral("尚未运行"),
                 !result.error.isEmpty() ? "error"
                 : present               ? "ready"
                                         : "empty");
  const bool statisticsOnly =
      !result.objects.isEmpty() &&
      std::all_of(result.objects.begin(), result.objects.end(), [](const ResultObject& o) {
        return o.type == "Value";
      });
  const bool decodeStatistics =
      std::any_of(result.objects.begin(), result.objects.end(), [](const ResultObject& o) {
        return o.label == QStringLiteral("有效比例");
      });
  ui_->summary->setText(!result.error.isEmpty() ? result.error
                        : present
                            ? QStringLiteral("%1 · %2")
                                  .arg(result.pipeline)
                                  .arg(!imageOnly ? (statisticsOnly ? QStringLiteral("%1 项统计")
                                                                    : QStringLiteral("%1 个对象"))
                                                        .arg(result.objects.size())
                                                  : QStringLiteral("1 张图像"))
                            : QString());
  if (calibration) {
    const auto& score = result.objects.first();
    QStringList metrics{QStringLiteral("重投影 RMS %1 px").arg(score.measure, 0, 'g', 6),
                        QStringLiteral("%1 个姿态").arg(int(score.values.value("views")))};
    if (result.objects.size() > 1 && result.objects[1].unit == "mm")
      metrics << QStringLiteral("%1 %2 mm")
                     .arg(result.objects[1].label)
                     .arg(result.objects[1].measure, 0, 'g', 6);
    ui_->summary->setText(metrics.join(QStringLiteral("  ·  ")));
  }
  if (result.error.isEmpty() && result.objects.size() == 1 &&
      result.objects.first().type == "Plane3D") {
    const auto& plane = result.objects.first().values;
    ui_->summary->setText(QStringLiteral("单位法向 (%1, %2, %3) · D %4 mm · RMS %5 mm")
                              .arg(plane.value("normalX"), 0, 'g', 5)
                              .arg(plane.value("normalY"), 0, 'g', 5)
                              .arg(plane.value("normalZ"), 0, 'g', 5)
                              .arg(plane.value("planeOffset"), 0, 'g', 6)
                              .arg(plane.value("planeRms"), 0, 'g', 5));
  }
  ui_->summary->setToolTip(result.error);
  if (decodeStatistics) {
    const auto qualityHelp = QStringLiteral(
        "执行完成仅表示算法已结束。有效比例以整幅相机图像像素数为分母；解码拒绝原因可重叠，不可"
        "直接"
        "相加；未配置质量判定时不自动判为 OK/NG。");
    ui_->summary->setToolTip(qualityHelp);
    for (int row = 0; row < ui_->results->rowCount(); ++row)
      for (int col = 0; col < ui_->results->columnCount(); ++col)
        if (auto* item = ui_->results->item(row, col)) item->setToolTip(qualityHelp);
  }
  ui_->objectInfo->setText(QStringLiteral("选中对象后查看坐标详情"));
  ui_->taskStatus->setText(!result.error.isEmpty() ? QStringLiteral("执行失败")
                           : present               ? QStringLiteral("执行完成")
                                                   : QStringLiteral("就绪"));
  if (decodeStatistics)
    ui_->objectInfo->setText(
        QStringLiteral("有效比例以整幅图像为分母；拒绝原因可重叠。执行完成不代表质量合格。"));
  ui_->variables->setRowCount(session_->document.hasImage() ? 1 : 0);
  if (session_->document.hasImage()) {
    cell(ui_->variables, 0, 0, QStringLiteral("原图"));
    cell(ui_->variables, 0, 1, "Image");
    cell(ui_->variables, 0, 2, "1");
  }
  if (present) {
    int row = ui_->variables->rowCount();
    ui_->variables->insertRow(row);
    cell(ui_->variables, row, 0, QStringLiteral("结果"));
    cell(
        ui_->variables, row, 1,
        !imageOnly ? (result.objects.isEmpty() ? "Object" : result.objects.first().type) : "Image");
    cell(ui_->variables, row, 2, !imageOnly ? QString::number(result.objects.size()) : "1");
  }
  int ng = 0, ok = 0;
  for (int i = 0; i < result.objects.size(); ++i) {
    const auto& object = result.objects[i];
    if (object.verdict == 0)
      ++ng;
    else if (object.verdict == 1)
      ++ok;
    for (auto it = object.values.begin(); it != object.values.end(); ++it) {
      const int row = ui_->variables->rowCount();
      ui_->variables->insertRow(row);
      cell(ui_->variables, row, 0, QString("对象 %1.%2").arg(i + 1).arg(it.key()));
      cell(ui_->variables, row, 1, "Number");
      cell(ui_->variables, row, 2, QString::number(it.value(), 'g', 12));
    }
  }
  if (ng || ok)
    ui_->summary->setText(
        ui_->summary->text() +
        QStringLiteral(" · 检测 %1 · OK %2 / NG %3").arg(ng ? "NG" : "OK").arg(ok).arg(ng));
  if (activeImageView()->qualityVisible() && !viewPinnedElsewhere())
    for (int i = 0; i < result.objects.size(); ++i)
      if (!result.objects[i].samples.isEmpty()) {
        for (int row = 0; row < ui_->results->rowCount(); ++row)
          if (ui_->results->item(row, 0) &&
              ui_->results->item(row, 0)->data(Qt::UserRole).toInt() == i) {
            ui_->results->setCurrentCell(row, 0);
            ui_->results->selectRow(row);
            break;
          }
        activeImageView()->selectResult(i);
        const auto& values = result.objects[i].values;
        ui_->objectInfo->setText(QStringLiteral("采样 %1 · RMS %2 px · 最大 %3 px · 容差外 %4")
                                     .arg(values.value("sampleCount"), 0, 'f', 0)
                                     .arg(values.value("rms"), 0, 'f', 3)
                                     .arg(values.value("maxResidual"), 0, 'f', 3)
                                     .arg(values.value("outsideTolerance"), 0, 'f', 0));
        break;
      }
  if (perTarget) {
    int succeeded = 0;
    for (const auto& target : result.instances)
      succeeded += target.state == NodeState::Success;
    ui_->summary->setText(
        ui_->summary->text() +
        QStringLiteral(" · 目标执行 %1 / %2").arg(succeeded).arg(result.instances.size()));
  }
  refreshExecutionTiming();
}

void MainWindow::refreshExecutionTiming(bool clear) {
  ui_->timingText.clear();
  ui_->workbenchTiming->clear();
  ui_->workbenchTiming->hide();
  if (!clear && !ui_->execution.busy() && !ui_->autoPreview->isActive() &&
      session_->activeImage >= 0 && session_->activeImage < session_->images.size()) {
    const auto& image = session_->images[session_->activeImage];
    if (session_->workflowMode) {
      const auto& result = image.workflowResult;
      if (image.workflowResultVersion == image.version && !result.pipeline.isEmpty())
        ui_->timingText = QStringLiteral("总耗时 %1 ms").arg(result.totalMs, 0, 'f', 2);
    } else {
      bool valid = image.resultVersion == image.baseVersion;
      if (session_->nodeContext()) {
        const auto& outputs = image.workflowResult.nodeOutputs;
        valid = image.workflowResultVersion == image.version && session_->selectedStep >= 0 &&
                session_->selectedStep < outputs.size() &&
                (outputs[session_->selectedStep].state == NodeState::Success ||
                 outputs[session_->selectedStep].state == NodeState::Error);
      }
      if (valid && !ui_->inspectedResult.pipeline.isEmpty()) {
        ui_->workbenchTiming->setText(
            QStringLiteral("算子耗时 %1 ms").arg(ui_->inspectedResult.algorithmMs, 0, 'f', 2));
        ui_->workbenchTiming->show();
      }
    }
  }
  const auto text = ui_->operatorStatusText + (session_->workflowMode && !ui_->timingText.isEmpty()
                                                   ? QStringLiteral(" · ") + ui_->timingText
                                                   : QString());
  ui_->operatorStatus->setText(text);
  ui_->operatorStatus->setToolTip(
      session_->workflowMode && !ui_->timingText.isEmpty()
          ? text + QStringLiteral("\n总耗时包含当前图像本次处理的数据准备与算子执行")
          : text);
}

void MainWindow::setResultState(const QString& text, const char* state) {
  ui_->resultState->setText(text);
  ui_->resultState->setProperty("state", state);
  ui_->resultState->style()->unpolish(ui_->resultState);
  ui_->resultState->style()->polish(ui_->resultState);
  ui_->resultState->update();
}

void MainWindow::refreshNodeOutput() {
  if (!session_->nodeContext()) return;
  auto* target = activeImageView();
  const int displayStep = viewNodeIndex();
  refreshViewIdentity();
  ui_->parameterPanel->setVisible(session_->selectedStep >= 0 ||
                                  session_->workflowMode && session_->selectedStep == -3);
  const auto& flow = session_->activeImage >= 0
                         ? session_->images[session_->activeImage].workflowResult
                         : session_->result;
  const bool stale =
      session_->activeImage >= 0 && session_->images[session_->activeImage].workflowResultVersion !=
                                        session_->images[session_->activeImage].version;
  ui_->workflowView->setOutputs(stale ? QVector<NodeOutput>{} : flow.nodeOutputs);
  refreshDiagnostics();
  if (trainingView() && !viewPinnedElsewhere()) {
    syncNodeSettings();
    updateRangeView();
    return;
  }
  refreshInputChoices();
  ui_->nodeInputImage = {};
  ui_->nodeInputDomain = {};
  ui_->nodeProcessedImage = {};
  const QString resource =
      session_->activeImage >= 0 ? session_->images[session_->activeImage].id : QString();
  const QString nodeIdentity =
      displayStep >= 0 ? session_->workflowIds.value(displayStep) : QString::number(displayStep);
  const bool viewedNodeChanged = target->property("outputNodeId").toString() != nodeIdentity;
  const bool preserve = target->hasImage() &&
                        target->property("resourceId").toString() == resource && !viewedNodeChanged;
  const bool hadRaster = target->hasResultImage();
  QImage base = session_->document.preview, raster;
  QPainterPath domain;
  QVector<ResultObject> objects;
  if (session_->document.hasImage()) {
    ui_->nodeInputImage = session_->document.image;
    ui_->nodeInputDomain = imageDomainPath(session_->document.image);
  }
  target->setProperty("resourceId", resource);
  target->setProperty("outputNode", displayStep);
  target->setProperty("outputNodeId", nodeIdentity);
  ui_->nodeOutputType->clear();
  ui_->nodeOutputType->setStyleSheet({});
  Result inspected;
  if (displayStep >= 0 && displayStep < session_->workflow.size() &&
      sourceTool(session_->workflow[displayStep].algorithm)) {
    const auto cell = resolveSourceData(
        session_->document, session_->workflow[displayStep].options.value("binding").toString());
    const int frame = session_->inputPreviewFrame(
        cell, session_->workflow[displayStep].options["binding"].toString());
    base = cell.frames.isEmpty() ? QImage() : makePreview(cell.frames[frame]).image;
    ui_->nodeInputImage = cell.frames.isEmpty() ? mv::MvImage() : cell.frames[frame];
    ui_->nodeInputDomain = imageDomainPath(ui_->nodeInputImage);
    inspected.outputImage = ui_->nodeInputImage;
    inspected.preview = base;
    inspected.pipeline = session_->nodeNames().value(displayStep);
    inspected.spatial =
        sourceViewData(cell, resource + "/" + session_->workflowIds.value(displayStep));
    if (xyzInput(session_->workflow[displayStep]) && !stale &&
        displayStep < flow.nodeOutputs.size() &&
        flow.nodeOutputs[displayStep].state == NodeState::Success) {
      inspected.spatial = flow.nodeOutputs[displayStep].spatial;
      inspected.outputImage = flow.nodeOutputs[displayStep].outputImage;
      inspected.preview = flow.nodeOutputs[displayStep].preview;
    }
    ui_->nodeOutputType->setText(outputSummary(session_->workflow[displayStep]));
    if (cell.frames.isEmpty()) target->setEmptyText(QStringLiteral("此输入暂无数据"));
  } else if (displayStep == -1 && session_->document.hasImage()) {
    base = session_->document.preview;
    ui_->nodeInputImage = session_->document.image;
    ui_->nodeInputDomain = imageDomainPath(ui_->nodeInputImage);
    inspected.outputImage = session_->document.image;
    inspected.preview = session_->document.preview;
    inspected.pipeline = QStringLiteral("图像输入");
    ui_->nodeOutputType->setText("Image");
  } else {
    const int index = displayStep == -2 ? session_->workflowOutput : displayStep;
    const bool valid =
        !stale && index >= 0 && index < session_->workflow.size() &&
        index < flow.nodeOutputs.size() &&
        flow.nodeOutputs[index].parameters.algorithm == session_->workflow[index].algorithm;
    if (valid && session_->document.hasImage()) {
      const auto& output = flow.nodeOutputs[index];
      inspected.error = output.error;
      if (output.state == NodeState::Success || !output.objects.isEmpty() ||
          !output.instances.isEmpty()) {
        ui_->nodeInputImage = output.inputImage;
        ui_->nodeInputDomain = imageDomainPath(ui_->nodeInputImage);
        ui_->nodeProcessedImage = output.outputImage;
        base = displayComposite(session_->document.preview, output.inputPreview,
                                imageDomainPath(output.inputImage));
        raster = output.preview;
        domain = imageDomainPath(output.outputImage);
        objects = output.objects;
        inspected.spatial = output.spatial;
        inspected.calibrationResult = output.calibrationResult;
        inspected.outputImage = output.outputImage;
        inspected.preview = output.preview;
        inspected.objects = output.objects;
        inspected.instances = output.instances;
        inspected.measureName = output.measureName;
        inspected.pipeline = session_->nodeNames()[index];
        inspected.algorithmMs = output.algorithmMs;
        inspected.totalMs = output.totalMs;
        inspected.steps = flow.steps;
        ui_->nodeOutputType->setText(outputSummary(output.parameters));
      } else if (output.state == NodeState::Pending) {
        inspected.pipeline = session_->nodeNames()[index];
        ui_->nodeOutputType->setText(QStringLiteral("未执行"));
      } else {
        inspected.pipeline = session_->nodeNames()[index];
        ui_->nodeOutputType->setStyleSheet("color:#c46c64;");
        ui_->nodeOutputType->setText(output.state == NodeState::Blocked
                                         ? QStringLiteral("上游失败")
                                         : QStringLiteral("执行失败"));
      }
    } else
      target->setEmptyText(displayStep == -3 ? QStringLiteral("选择流程节点查看输出")
                                             : QStringLiteral("节点尚未运行\n运行后显示真实输出"));
  }
  if (displayStep >= 0 && displayStep < session_->workflow.size() &&
      session_->workflow[displayStep].algorithm == Algorithm::StereoCalibration &&
      !inspected.spatial) {
    const int source = rangeForNode(displayStep).dataA;
    if (source >= 0 && source < session_->workflow.size() &&
        sourceTool(session_->workflow[source].algorithm))
      inspected.spatial = sourceViewData(
          resolveSourceData(session_->document,
                            session_->workflow[source].options["binding"].toString()),
          resource + "/" + session_->workflowIds.value(displayStep));
  }
  if (!session_->workflowMode && displayStep < 0) {
    base = {};
    ui_->nodeInputImage = {};
    ui_->nodeInputDomain = {};
  }
  if (session_->workflowMode && target->compareEnabled() && !ui_->compareNodeInput)
    base = session_->document.preview;
  target->setComparisonLabel(session_->workflowMode && ui_->compareNodeInput
                                 ? QStringLiteral("节点输入")
                                 : QStringLiteral("原始图像"));
  target->setImage(base, preserve);
  target->setResultImage(raster, domain);
  target->setResults(objects);
  const auto range = viewPinnedElsewhere() ? rangeForNode(displayStep) : session_->effectiveRange();
  target->setRoi(viewPinnedElsewhere() ? range.scope == ScopeMode::Manual ? range.roi : Roi{}
                                       : currentNodeRoi());
  target->setRangeOverlay(
      (range.scope == ScopeMode::Region || range.poseSource != -1 || !range.exclusions.isEmpty()) &&
              ui_->nodeInputImage.CountObj() && !stale
          ? imageDomainPath(ui_->nodeInputImage)
          : QPainterPath{});
  if (!preserve || !hadRaster) {
    target->setLayerVisible(ImageView::Layer::Original, true);
    target->setLayerVisible(ImageView::Layer::Processed, !raster.isNull());
  }
  QString displayedPath = session_->document.imagePath;
  if (displayStep >= 0 && displayStep < session_->workflow.size() &&
      sourceTool(session_->workflow[displayStep].algorithm)) {
    const auto cell = resolveSourceData(
        session_->document, session_->workflow[displayStep].options.value("binding").toString());
    if (!cell.paths.isEmpty())
      displayedPath = cell.paths[session_->inputPreviewFrame(
          cell, session_->workflow[displayStep].options["binding"].toString())];
  }
  target->setImageName(target->hasImage() ? QFileInfo(displayedPath).fileName() : QString());
  inspectResult(viewPinnedElsewhere() ? session_->resultForNode(session_->selectedStep == -2
                                                                    ? session_->workflowOutput
                                                                    : session_->selectedStep)
                                      : inspected);
  syncNodeSettings();
  if (stale && displayStep != -1)
    setResultState(ui_->execution.busy() ? QStringLiteral("正在计算") : QStringLiteral("等待运行"),
                   "running");
  refreshProperties();
  updateActions();
  syncViewTools();
  refreshViewIdentity();
  refreshRangeContext();
  if (session_->workflowMode) {
    const bool hadPoints = ui_->spatialView && !ui_->spatialView->points.isEmpty();
    const bool hasPoints = inspected.spatial && !inspected.spatial->points.isEmpty();
    // Follow node navigation and newly available results. Ordinary refreshes
    // of the same result leave the user's 2D/3D buttons as set.
    if (viewedNodeChanged || hadPoints != hasPoints) {
      ui_->view3d->setChecked(hasPoints);
      if (!hasPoints) ui_->view2d->setChecked(true);
    }
  }
  refreshSpatialView(inspected.spatial);
}

void MainWindow::syncViewTools() {
  if (!ui_->view) return;
  for (auto* target : {ui_->view, ui_->nodeView}) {
    if (!target) continue;
    const bool loaded = target->hasImage();
    for (const auto* name : {"viewTools", "layerTools"})
      if (auto* rail = target->findChild<QWidget*>(name, Qt::FindDirectChildrenOnly))
        rail->setVisible(loaded);
    const bool dark = qApp->palette().color(QPalette::Window).lightness() < 128;
    const QStringList icons{"image", "result", "rect", target->elementIcon()};
    const QStringList colors{dark ? "#cbd7e6" : "#748197", dark ? "#b3a2ff" : "#8062c7",
                             dark ? "#ffc465" : "#b57a22", target->elementColor().name()};
    for (int i = 0; i < 4; ++i)
      if (auto* b = target->findChild<QToolButton*>("layerButton" + QString::number(i))) {
        const QSignalBlocker block(b);
        b->setChecked(target->layerVisible(static_cast<ImageView::Layer>(i)));
        b->setEnabled(loaded && (i != 1 || target->hasResultImage()) &&
                      (i != 3 || target->hasElements()));
        b->setIcon(studioIcon(icons[i], QColor(colors[i])));
        b->setStyleSheet(
            QStringLiteral("QToolButton:checked{border-left:2px solid %1;}").arg(colors[i]));
        if (i == 3) b->setToolTip(target->elementDescription());
      }
    if (auto* b = target->findChild<QToolButton*>("compareButton")) {
      const QSignalBlocker block(b);
      b->setEnabled(loaded && target->hasResultImage());
      b->setChecked(target->compareEnabled());
    }
    if (auto* b = target->findChild<QToolButton*>("actualSizeButton")) b->setEnabled(loaded);
    for (auto* button : target->findChildren<QToolButton*>())
      if (button->property("imageTool").isValid()) {
        const QSignalBlocker guard(button);
        const int tool = button->property("imageTool").toInt();
        button->setChecked(int(target->tool()) == tool ||
                           target->tool() == ImageView::Tool::RotatedRectangle &&
                               tool == int(ImageView::Tool::Rectangle) ||
                           target->tool() == ImageView::Tool::Annulus &&
                               tool == int(ImageView::Tool::Circle));
        button->setEnabled(loaded &&
                           (tool == int(ImageView::Tool::Pan) ||
                            tool == int(ImageView::Tool::Select) || target->roiEditingEnabled()));
      }
  }
  const auto* active = session_->workflowMode ? ui_->nodeView : ui_->view;
  const bool loaded = active->hasImage();
  if (ui_->zoomStatus) {
    ui_->zoomStatus->setText(QStringLiteral("图像 %1%").arg(active->zoom() * 100, 0, 'f', 0));
    ui_->zoomStatus->setVisible(loaded && ui_->view2d && ui_->view2d->isChecked());
  }
  for (const auto& pair :
       QVector<QPair<QAction*, ImageView::Tool>>{{ui_->selectAction, ImageView::Tool::Select},
                                                 {ui_->panAction, ImageView::Tool::Pan},
                                                 {ui_->rectangleAction, ImageView::Tool::Rectangle},
                                                 {ui_->circleAction, ImageView::Tool::Circle}})
    if (pair.first) {
      const QSignalBlocker block(pair.first);
      pair.first->setEnabled(loaded && (pair.second == ImageView::Tool::Pan ||
                                        pair.second == ImageView::Tool::Select ||
                                        active->roiEditingEnabled()));
      pair.first->setChecked(active->tool() == pair.second ||
                             active->tool() == ImageView::Tool::RotatedRectangle &&
                                 pair.second == ImageView::Tool::Rectangle ||
                             active->tool() == ImageView::Tool::Annulus &&
                                 pair.second == ImageView::Tool::Circle);
    }
  if (ui_->overlayAction) {
    const QSignalBlocker block(ui_->overlayAction);
    ui_->overlayAction->setChecked(active->layerVisible(ImageView::Layer::Elements));
  }
  if (ui_->clearRoiAction) ui_->clearRoiAction->setEnabled(loaded && active->roiEditingEnabled());
}

}  // namespace workbench
