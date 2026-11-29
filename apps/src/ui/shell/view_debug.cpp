// Copyright 2026 MVKit contributors
// SPDX-License-Identifier: Apache-2.0
#include "ui/shell/main_window.hpp"
#include "ui/shell/shell_state.hpp"
#include "ui/views/image_view.hpp"
#include "ui/widgets/basic_parameter_panel.hpp"
#include "ui/widgets/filmstrip_widget.hpp"
#include <QDockWidget>
#include <QAction>
#include "ui/style/appearance.hpp"
#include "ui/widgets/node_view_dock.hpp"
#include <QFileInfo>
#include <QSignalBlocker>
#include <QTabWidget>
#include <QToolButton>

namespace workbench {
int MainWindow::viewNodeIndex() const {
  if (session_->workflowMode && !ui_->pinnedViewNode.isEmpty()) {
    const int pinned = session_->workflowIds.indexOf(ui_->pinnedViewNode);
    if (pinned >= 0) return pinned;
  }
  return session_->selectedStep == -2 ? session_->workflowOutput : session_->selectedStep;
}

bool MainWindow::viewPinnedElsewhere() const {
  return session_->workflowMode && !ui_->pinnedViewNode.isEmpty() &&
         session_->workflowIds.contains(ui_->pinnedViewNode) &&
         viewNodeIndex() !=
             (session_->selectedStep == -2 ? session_->workflowOutput : session_->selectedStep);
}

void MainWindow::refreshViewIdentity() {
  if (!ui_->pinView) return;
  if (!ui_->pinnedViewNode.isEmpty() && !session_->workflowIds.contains(ui_->pinnedViewNode))
    ui_->pinnedViewNode.clear();
  const bool pinned = !ui_->pinnedViewNode.isEmpty();
  const int index = viewNodeIndex();
  const auto name = index == -1 ? QStringLiteral("原始图像")
                                : session_->nodeNames().value(index, QStringLiteral("未选择节点"));
  const bool training = trainingView() && !viewPinnedElsewhere();
  const auto* model = training ? session_->currentModel() : nullptr;
  const auto resourcePath = model ? model->referencePath : session_->document.imagePath;
  const auto title = QStringLiteral("视图 · ") + name +
                     (pinned ? QStringLiteral(" · 固定") : QString()) +
                     (training ? QStringLiteral(" · 模板") : QString());
  ui_->nodeViewTabs->setTabText(0, title);
  ui_->nodeViewTabs->setTabToolTip(
      0, QStringLiteral("%1\n图像：%2\n%3%4")
             .arg(title, QFileInfo(resourcePath).fileName(),
                  pinned ? QStringLiteral("固定节点；仍显示当前图像的本次新结果")
                         : QStringLiteral("跟随当前所选节点"),
                  viewPinnedElsewhere()
                      ? QStringLiteral("\n参数及结果表属于所选节点；解除固定或选回此节点后编辑 ROI")
                      : QString()));
  ui_->nodeView->setProperty("viewSourceLabel", title);
  const QSignalBlocker block(ui_->pinView);
  ui_->pinView->setChecked(pinned);
  ui_->pinView->setEnabled(pinned || index >= 0 && index < session_->workflow.size());
  ui_->pinView->setToolTip(pinned ? QStringLiteral("解除固定，跟随所选节点")
                                  : QStringLiteral("固定观察此节点；切换参数时视图保持"));
  ui_->compareSource->setVisible(ui_->nodeView->compareEnabled());
  ui_->compareSource->setToolTip(ui_->compareNodeInput ? QStringLiteral("对比：节点输入 ↔ 输出")
                                                       : QStringLiteral("对比：原始图像 ↔ 输出"));
  ui_->floatView->setToolTip(ui_->nodeOutputDock->isFloating() ? QStringLiteral("停靠视图")
                                                               : QStringLiteral("弹出并放大视图"));
  ui_->floatView->setAccessibleName(ui_->floatView->toolTip());
  ui_->floatView->setIcon(studioIcon(ui_->nodeOutputDock->isFloating() ? "dock" : "maximize"));
  if (auto* redock = findChild<QAction*>("dockNodeViewAction"))
    redock->setEnabled(ui_->nodeOutputDock->isFloating());
}

void MainWindow::setNodeViewFloating(bool floating) {
  static_cast<NodeViewDock*>(ui_->nodeOutputDock)->setExpandedFloating(floating);
  refreshViewIdentity();
}
}  // namespace workbench
