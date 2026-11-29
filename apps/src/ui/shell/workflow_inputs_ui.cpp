// Copyright 2026 MVKit contributors
// SPDX-License-Identifier: Apache-2.0
#include "ui/shell/main_window.hpp"
#include "ui/shell/shell_state.hpp"
#include "ui/views/image_view.hpp"
#include "ui/widgets/basic_parameter_panel.hpp"
#include "ui/widgets/filmstrip_widget.hpp"
#include "model/workflow_ports.hpp"
#include <QComboBox>
#include <QMenu>
#include <QSignalBlocker>
#include <QJsonArray>
#include <algorithm>

#include "model/input_data.hpp"

namespace workbench {
void MainWindow::fillNamedInput(QComboBox* box, int target, const QString& slot) {
  if (target < 0 || target >= session_->workflow.size()) return;
  const QSignalBlocker block(box);
  box->clear();
  QString label = slot;
  for (const auto& port : inputPorts(session_->workflow[target]))
    if (port.key == slot) label = port.label;
  box->setAccessibleName(label);
  box->setToolTip(
      QStringLiteral("选择上游节点的具体输出；唯一可用输出自动选择。视图切换不会改变此绑定。"));
  box->addItem(label + QStringLiteral(" · 请选择来源"), -2);
  const auto names = session_->nodeNames();
  for (int node : workflowAncestors(session_->workflowLinks, target)) {
    if (node < 0) {
      if (slot == "Image") box->addItem(QStringLiteral("原始图像"), -1);
      continue;
    }
    for (const auto& port :
         compatibleOutputs(session_->portParameters(node), session_->workflow[target], slot)) {
      box->addItem(label + " · " + names[node] + " → " + port.label, node);
      box->setItemData(box->count() - 1, port.key, Qt::UserRole + 1);
      box->setItemData(box->count() - 1, port.type + " · " + port.key, Qt::ToolTipRole);
    }
  }
  const auto settings = rangeForNode(target);
  auto ref = inputBinding(settings, slot);
  if (slot == "Image" && !settings.inputs.contains(slot))
    ref.node = session_->workflowInputs.value(target, -2);
  int selected = -1;
  for (int row = 1; row < box->count(); ++row)
    if (box->itemData(row).toInt() == ref.node &&
        (box->itemData(row, Qt::UserRole + 1).toString() == ref.output ||
         ref.output.isEmpty() &&
             (ref.node < 0 ||
              outputType(session_->workflow[ref.node]) == "Image" && slot == "Image")))
      selected = row;
  if (selected < 0 && ref.node == -2 && !settings.inputs.contains(slot) && box->count() == 2)
    selected = 1;
  if (selected < 0 && (settings.inputs.contains(slot) || ref.node >= 0)) {
    box->addItem(label + QStringLiteral(" · 原选择已失效，请重新选择"), ref.node);
    selected = box->count() - 1;
    box->setItemData(selected, ref.output, Qt::UserRole + 1);
    box->setItemData(selected, QColor("#c95757"), Qt::ForegroundRole);
  }
  box->setCurrentIndex(std::max(0, selected));
  box->setEnabled(!ui_->runQueue.active());
}

void MainWindow::chooseNamedInput(int target, const QString& slot, int source) {
  if (target < 0 || target >= session_->workflow.size() || source < 0 ||
      source >= session_->workflow.size())
    return;
  if (slot.isEmpty()) {
    struct Choice {
      QString slot, label, output;
    };

    QVector<Choice> choices;
    for (const auto& in : inputPorts(session_->workflow[target]))
      for (const auto& out :
           compatibleOutputs(session_->portParameters(source), session_->workflow[target], in.key))
        choices.append({in.key, out.label + " → " + in.label, out.key});
    if (choices.size() == 1) {
      bindNamedInput(target, choices.first().slot, source, choices.first().output);
      return;
    }
    if (choices.isEmpty()) return;
    QMenu menu(this);
    for (const auto& choice : choices) {
      auto* action = menu.addAction(choice.label);
      connect(action, &QAction::triggered, this, [=] {
        bindNamedInput(target, choice.slot, source, choice.output);
      });
    }
    menu.exec(QCursor::pos());
    return;
  }
  const auto choices =
      compatibleOutputs(session_->portParameters(source), session_->workflow[target], slot);
  if (choices.size() == 1) {
    bindNamedInput(target, slot, source, choices.first().key);
    return;
  }
  if (choices.isEmpty()) return;
  QMenu menu(this);
  for (const auto& port : choices) {
    auto* action = menu.addAction(session_->nodeNames()[source] + " → " + port.label);
    connect(action, &QAction::triggered, this, [=] {
      bindNamedInput(target, slot, source, port.key);
    });
  }
  menu.exec(QCursor::pos());
}

void MainWindow::bindNamedInput(int target, const QString& slot, int source,
                                const QString& output) {
  if (ui_->runQueue.active() || target < 0 || target >= session_->workflow.size() || source < 0 ||
      source >= session_->workflow.size())
    return;
  const auto choices =
      compatibleOutputs(session_->portParameters(source), session_->workflow[target], slot);
  if (std::none_of(choices.begin(), choices.end(), [&](const OutputPort& p) {
        return p.key == output;
      }))
    return;
  auto links = session_->workflowLinks;
  if (!workflowAncestors(links, target).contains(source)) links[target].append(source);
  try {
    workflowOrder(WorkflowGraphView(session_->workflow, session_->workflowInputs, links), true);
  } catch (...) {
    return;
  }
  EditGuard edit(*this, QStringLiteral("选择具名输出"));
  if (!confirmInputMerge(source, target)) return;
  session_->workflowLinks = links;
  auto set = [&](NodeSettings& s) {
    setInputBinding(s, slot, {source, output});
    if (slot == "Region") s.scope = ScopeMode::Region;
    if (slot == "Match") s.poseReferenceSet = false;
  };
  set(session_->sharedRanges[target]);
  for (auto& item : session_->images)
    if (target < item.document.nodeSettings.size()) set(item.document.nodeSettings[target]);
  if (target < session_->document.nodeSettings.size()) set(session_->document.nodeSettings[target]);
  if (slot == "Image") session_->workflowInputs[target] = source;
  if (slot == "ObjectB" && session_->workflow[target].algorithm == Algorithm::CloudSelect)
    session_->workflow[target].options["selection"] = 1;
  if (slot == "ObjectA" && session_->workflow[target].algorithm == Algorithm::Judge &&
      output.startsWith("value:"))
    session_->workflow[target].options["field"] = "value";
  if (session_->workflow[target].algorithm == Algorithm::StereoRectify)
    session_->workflow[target].options["multiView"] = 0;
  session_->selectedStep = target;
  workflowChanged();
}
}  // namespace workbench
