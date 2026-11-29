// Copyright 2026 MVKit contributors
// SPDX-License-Identifier: Apache-2.0
#include "ui/shell/main_window.hpp"
#include "ui/shell/shell_state.hpp"
#include "ui/views/image_view.hpp"
#include "ui/widgets/basic_parameter_panel.hpp"
#include "ui/widgets/filmstrip_widget.hpp"
#include <QComboBox>
#include <QDockWidget>
#include <QDoubleSpinBox>
#include <QLabel>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStyle>
#include <QTabBar>
#include <QTableWidget>
#include <QTabWidget>
#include <QToolButton>
#include "operators/operator_registry.hpp"
#include "ui/widgets/parameter_grid.hpp"

namespace workbench {
void MainWindow::resetOperatorParameters() {
  if (ui_->runQueue.active() || (session_->nodeContext() && session_->selectedStep < 0)) return;
  EditGuard edit(*this, QStringLiteral("恢复算子默认参数"));
  ui_->parameterPanel->resetDefaults(session_->document.parameters, ui_->geometryFields);
  syncParameters();
  parametersChanged();
}

void MainWindow::updateParameterGuidance() {
  ui_->parameterPanel->updateGuidance(session_->document.parameters);
}

int MainWindow::selectedResultObject() const {
  const auto* item = ui_->results->item(ui_->results->currentRow(), 0);
  return item && item->data(Qt::UserRole).isValid() ? item->data(Qt::UserRole).toInt() : -1;
}

void MainWindow::selectResultObject(int index, bool focus) {
  if (viewPinnedElsewhere() || index < 0 || index >= ui_->inspectedResult.objects.size()) return;
  if (!ui_->calibrationDetails->isHidden())
    ui_->calibrationDetails->setCurrentIndex(
        ui_->inspectedResult.objects[index].type == "Point" ? 1 : 0);
  for (int row = 0; row < ui_->results->rowCount(); ++row) {
    auto* item = ui_->results->item(row, 0);
    if (item && item->data(Qt::UserRole).toInt() == index) {
      ui_->results->setCurrentCell(row, 0);
      ui_->results->selectRow(row);
      ui_->results->scrollToItem(item);
      ui_->outputDock->show();
      ui_->outputDock->raise();
      ui_->outputTabs->setCurrentWidget(ui_->results->parentWidget());
      if (focus) activeImageView()->focusResult(index);
      return;
    }
  }
}

void MainWindow::refreshRangeContext() {
  if (!ui_->roiPurpose || !ui_->nodeView) return;
  auto* view = activeImageView();
  const bool pinned = viewPinnedElsewhere();
  const auto range = pinned ? rangeForNode(viewNodeIndex()) : session_->effectiveRange();
  const bool training = trainingView() && !pinned;
  const auto tool = pinned && viewNodeIndex() >= 0 ? session_->workflow[viewNodeIndex()].algorithm
                                                   : session_->document.parameters.algorithm;
  const bool match = tool == Algorithm::ShapeMatch || tool == Algorithm::NccMatch;
  QString role = training ? QStringLiteral("训练范围")
                 : match  ? QStringLiteral("搜索范围")
                          : QStringLiteral("处理范围");
  if (!pinned && ui_->roiPurpose->currentIndex() > 0) role = ui_->roiPurpose->currentText();
  QString relation =
      training ? QStringLiteral("模板参考坐标")
      : range.scope == ScopeMode::Region
          ? QStringLiteral("引用：%1")
                .arg(session_->nodeNames().value(range.regionSource, QStringLiteral("未连接")))
      : range.poseSource != -1
          ? QStringLiteral("跟随：%1")
                .arg(session_->nodeNames().value(range.poseSource, QStringLiteral("未连接")))
          : QStringLiteral("固定图像坐标");
  QPointF origin = range.referencePosition;
  double angle = range.referenceAngle;
  bool frame = false;
  if (!training && range.poseSource >= 0 && range.poseReferenceSet && session_->activeImage >= 0) {
    const auto& image = session_->images[session_->activeImage];
    if (image.workflowResultVersion == image.version &&
        range.poseSource < image.workflowResult.nodeOutputs.size()) {
      const auto& pose = image.workflowResult.nodeOutputs[range.poseSource];
      if (pose.state == NodeState::Success && range.poseInstance < pose.objects.size()) {
        origin = pose.objects[range.poseInstance].center;
        angle = pose.objects[range.poseInstance].angle;
        frame = true;
      }
    }
    relation += frame ? QStringLiteral(" · 当前坐标") : QStringLiteral(" · 等待定位");
  }
  if (range.iteratePose)
    relation += QStringLiteral(" · 逐目标 / 参考 %1").arg(range.poseInstance + 1);
  if (pinned)
    relation += QStringLiteral(" · 只读");
  else if (!training)
    relation +=
        (session_->nodeContext() ? session_->document.rangeOverrides.value(session_->selectedStep)
                                 : session_->document.workbenchOverrides.value(int(tool)))
            ? QStringLiteral(" · 此图")
            : QStringLiteral(" · 共用");
  view->setRangeContext(role + QStringLiteral(" · ") + relation,
                        training || range.scope != ScopeMode::Full || range.poseSource != -1 ||
                            !range.exclusions.isEmpty(),
                        origin, angle, frame);
}
}  // namespace workbench
