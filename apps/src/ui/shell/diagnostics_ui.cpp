// Copyright 2026 MVKit contributors
// SPDX-License-Identifier: Apache-2.0
#include <QComboBox>
#include <QDockWidget>
#include <QDoubleSpinBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QSpinBox>
#include <QTabBar>
#include <QTabWidget>
#include <QToolButton>

#include "ui/shell/main_window.hpp"
#include "ui/shell/shell_state.hpp"
#include "ui/views/image_view.hpp"
#include "ui/widgets/basic_parameter_panel.hpp"
#include "ui/widgets/filmstrip_widget.hpp"
#include "ui/views/workflow_view.hpp"
#include "model/workflow_ports.hpp"
#include "operators/range_model.hpp"

namespace workbench {
void MainWindow::refreshDiagnostics() {
  if (!ui_->locateIssue) return;
  ui_->issueNode = -3;
  ui_->issueField.clear();
  QString reason;
  if (!session_->document.hasImage()) {
    ui_->locateIssue->hide();
    return;
  }
  int node = session_->selectedStep == -2 ? session_->workflowOutput : session_->selectedStep;
  const QVector<NodeOutput>* outputs = nullptr;
  if (session_->nodeContext() && session_->activeImage >= 0 &&
      session_->activeImage < session_->images.size() &&
      session_->images[session_->activeImage].workflowResultVersion ==
          session_->images[session_->activeImage].version)
    outputs = &session_->images[session_->activeImage].workflowResult.nodeOutputs;
  if (outputs) {
    if (node >= 0 && node < outputs->size() && (*outputs)[node].state == NodeState::Blocked) {
      for (int upstream : workflowAncestors(session_->workflowLinks, node))
        if (upstream >= 0 && upstream < outputs->size() &&
            (*outputs)[upstream].state == NodeState::Error) {
          node = upstream;
          break;
        }
    }
    if (node < 0 || node >= outputs->size() ||
        ((*outputs)[node].state != NodeState::Error &&
         (*outputs)[node].state != NodeState::Blocked)) {
      for (int i = 0; i < outputs->size(); ++i)
        if ((*outputs)[i].state == NodeState::Error) {
          node = i;
          break;
        }
    }
    if (node >= 0 && node < outputs->size() &&
        ((*outputs)[node].state == NodeState::Error ||
         (*outputs)[node].state == NodeState::Blocked))
      reason = (*outputs)[node].error;
    if (node >= 0 && node < outputs->size() && (*outputs)[node].state == NodeState::Blocked) {
      const auto bound = rangeForNode(node);
      if (bound.poseSource >= 0 && bound.poseSource < outputs->size() &&
          (*outputs)[bound.poseSource].state == NodeState::Success &&
          bound.poseInstance >= (*outputs)[bound.poseSource].objects.size()) {
        node = bound.poseSource;
        ui_->issueField = "parameters";
      }
    }
  }
  const bool validNode = node >= 0 && node < session_->workflow.size();
  if (session_->nodeContext() && !validNode) {
    ui_->locateIssue->hide();
    return;
  }
  const auto& p =
      session_->nodeContext() ? session_->workflow[node] : session_->document.parameters;
  const auto range = session_->nodeContext() ? rangeForNode(node) : session_->effectiveRange();
  try {
    p.validate();
  } catch (const std::exception& error) {
    reason = QString::fromUtf8(error.what());
    ui_->issueField = "parameters";
  }
  if (range.iteratePose && range.scope == ScopeMode::Full) {
    reason = QStringLiteral("逐目标处理需要明确的处理范围");
    ui_->issueField = "scope";
  } else if (session_->nodeContext() && dataTool(p.algorithm) &&
             (range.dataA < 0 || needsSecondInput(p) && range.dataB < 0)) {
    reason = QStringLiteral("请连接类型化输入 A/B 并选择有效对象");
    ui_->issueField = "data";
  } else if (session_->nodeContext() && !sourceTool(p.algorithm) && !captureTool(p.algorithm) &&
             !dataTool(p.algorithm) && session_->workflowInputs.value(node, -2) < -1) {
    reason = QStringLiteral("未连接有效图像输入");
    ui_->issueField = "input";
  } else if (range.scope == ScopeMode::Region && range.regionSource < 0) {
    reason = QStringLiteral("区域来源未连接");
    ui_->issueField = "region";
  } else if (range.poseSource == -2 || range.poseSource >= 0 && !range.poseReferenceSet) {
    reason = QStringLiteral("请连接定位来源并设置参考位置");
    ui_->issueField = "pose";
  } else if (p.algorithm == Algorithm::ShapeMatch || p.algorithm == Algorithm::NccMatch) {
    const auto* model = findModel(session_->models, range.modelId);
    if (!model || !model->artifactOnly &&
                      (model->preview.isNull() || model->trainingRoi.kind == RoiKind::None)) {
      reason = QStringLiteral("请加载模板文件，或在模板页设置参考图像和训练范围");
      ui_->issueField = "template";
    }
  }
  if (!session_->nodeContext() && reason.isEmpty() && !session_->result.error.isEmpty())
    reason = session_->result.error;
  if (!reason.isEmpty()) {
    ui_->issueNode = session_->nodeContext() ? node : -1;
    if (ui_->issueField.isEmpty()) ui_->issueField = "logs";
  }
  ui_->locateIssue->setVisible(!reason.isEmpty());
  ui_->locateIssue->setEnabled(!ui_->runQueue.active() && !ui_->execution.busy());
  ui_->locateIssue->setText(ui_->issueField == "template" ? QStringLiteral("检查模板")
                            : ui_->issueField == "logs"   ? QStringLiteral("定位报错")
                                                          : QStringLiteral("检查配置"));
  ui_->locateIssue->setToolTip(
      (session_->nodeContext() ? session_->nodeNames().value(node)
                               : operatorDefinition(p.algorithm).name) +
      QStringLiteral("：") + reason +
      QStringLiteral("\n定位时视图跟随问题节点；不会自动修改配置或弹出对话框"));
  ui_->locateIssue->setProperty("issueNode", ui_->issueNode);
  ui_->locateIssue->setProperty("issueField", ui_->issueField);
}

void MainWindow::locateIssue() {
  if (ui_->runQueue.active() || ui_->execution.busy() || ui_->issueNode < -1) return;
  const int node = ui_->issueNode;
  const auto field = ui_->issueField;
  ui_->pinnedViewNode.clear();
  if (session_->nodeContext() && node >= 0) {
    if (session_->workflowMode)
      ui_->workflowView->focusNode(node);
    else
      debugNode(session_->workflowIds.value(node));
  }
  if (field == "logs") {
    ui_->outputDock->show();
    ui_->outputDock->raise();
    ui_->outputTabs->setCurrentWidget(ui_->logs);
    return;
  }
  ui_->outputDock->show();
  ui_->outputDock->raise();
  ui_->outputTabs->setCurrentWidget(ui_->operatorScroll);
  QWidget* target = nullptr;
  if (field == "scope")
    target = ui_->nodeScope;
  else if (field == "data")
    target = ui_->geometryA;
  else if (field == "input")
    target = ui_->nodeInput;
  else if (field == "region")
    target = ui_->regionInput;
  else if (field == "pose")
    target = session_->effectiveRange().poseSource < 0 ? static_cast<QWidget*>(ui_->poseInput)
                                                       : ui_->referencePose;
  else if (field == "template") {
    ui_->matchingTabs->setCurrentIndex(1);
    target = session_->currentModel() ? static_cast<QWidget*>(ui_->editRange) : ui_->loadTemplate;
  } else {
    target = ui_->parameterPanel->primaryFieldForAlgorithm(session_->document.parameters.algorithm);
  }
  if (target) {
    ui_->operatorScroll->ensureWidgetVisible(target);
    target->setFocus(Qt::OtherFocusReason);
  }
}
}  // namespace workbench
