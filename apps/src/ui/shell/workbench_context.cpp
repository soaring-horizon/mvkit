// Copyright 2026 MVKit contributors
// SPDX-License-Identifier: Apache-2.0
#include <QComboBox>
#include <QFileInfo>
#include <QDockWidget>
#include <QHash>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QScrollBar>
#include <QSet>
#include <QSettings>
#include <QSignalBlocker>
#include <QSplitter>
#include <QTreeWidget>
#include <QToolButton>
#include <QUuid>
#include <QVBoxLayout>
#include <stdexcept>

#include "ui/style/appearance.hpp"
#include "ui/style/operator_icons.hpp"
#include "ui/shell/main_window.hpp"
#include "ui/shell/shell_state.hpp"
#include "ui/views/image_view.hpp"
#include "ui/widgets/basic_parameter_panel.hpp"
#include "ui/widgets/filmstrip_widget.hpp"
#include "operators/operator_registry.hpp"
#include "model/spatial_data.hpp"
#include "ui/widgets/responsive_widgets.hpp"
#include "ui/views/workflow_view.hpp"

#include "model/workflow_ports.hpp"
#include "operators/structured_light.hpp"

namespace workbench {
void MainWindow::buildNodeLibrary(QWidget* page, QDockWidget* resources) {
  ui_->operatorsTitle = page->findChild<QLabel*>("operatorsHeading");
  ui_->librarySplit = new ViewSplitter(Qt::Vertical, resources);
  ui_->librarySplit->setObjectName("workbenchLibrarySplit");
  ui_->librarySplit->setHandleWidth(5);
  ui_->librarySplit->setChildrenCollapsible(false);
  ui_->librarySplit->addWidget(page);
  ui_->nodeLibraryPanel = new QWidget(ui_->librarySplit);
  auto* layout = new QVBoxLayout(ui_->nodeLibraryPanel);
  layout->setContentsMargins(6, 6, 6, 6);
  auto* title = new QLabel(QStringLiteral("流程节点"), ui_->nodeLibraryPanel);
  title->setObjectName("flowNodesHeading");
  layout->addWidget(title);
  auto* search = new QLineEdit(ui_->nodeLibraryPanel);
  search->setObjectName("nodeSearch");
  search->setPlaceholderText(QStringLiteral("搜索流程节点…"));
  layout->addWidget(search);
  ui_->nodeLibrary = new QTreeWidget(ui_->nodeLibraryPanel);
  ui_->nodeLibrary->setObjectName("workflowNodeLibrary");
  ui_->nodeLibrary->setHeaderHidden(true);
  ui_->nodeLibrary->setIconSize(QSize(16, 16));
  ui_->nodeLibrary->setRootIsDecorated(false);
  ui_->nodeLibrary->setDragEnabled(false);
  ui_->nodeLibrary->setContextMenuPolicy(Qt::CustomContextMenu);
  layout->addWidget(ui_->nodeLibrary, 1);
  ui_->librarySplit->addWidget(ui_->nodeLibraryPanel);
  ui_->librarySplit->setSizes({430, 300});
  if (session_->persistSettings) {
    QSettings settings;
    ui_->librarySplit->restoreState(settings.value("window/workbenchLibrarySplit").toByteArray());
  }
  resources->setWidget(ui_->librarySplit);
  connect(search, &QLineEdit::textChanged, this, [this](const QString& text) {
    for (int i = 0; i < ui_->nodeLibrary->topLevelItemCount(); ++i) {
      auto* item = ui_->nodeLibrary->topLevelItem(i);
      item->setHidden(!item->text(0).contains(text, Qt::CaseInsensitive));
    }
  });
  connect(ui_->nodeLibrary, &QTreeWidget::itemClicked, this, [this](QTreeWidgetItem* item) {
    debugNode(item->data(0, Qt::UserRole).toString());
  });
  connect(ui_->nodeLibrary, &QTreeWidget::customContextMenuRequested, this,
          [this](QPoint position) {
            auto* item = ui_->nodeLibrary->itemAt(position);
            if (!item || ui_->runQueue.active()) return;
            const auto id = item->data(0, Qt::UserRole).toString();
            QMenu menu;
            auto* debug = menu.addAction(QStringLiteral("调试此节点"));
            auto* rename = menu.addAction(QStringLiteral("重命名…"));
            auto* action = menu.exec(ui_->nodeLibrary->viewport()->mapToGlobal(position));
            if (action == debug)
              debugNode(id);
            else if (action == rename)
              requestNodeRename(session_->workflowIds.indexOf(id));
          });
  refreshNodeLibrary();
}

void MainWindow::refreshNodeLibrary() {
  if (!ui_->nodeLibrary) return;
  const QSignalBlocker block(ui_->nodeLibrary);
  const int scroll = ui_->nodeLibrary->verticalScrollBar()->value();
  QVector<int> order;
  try {
    order = workflowOrder(
        WorkflowGraphView(session_->workflow, session_->workflowInputs, session_->workflowLinks),
        true);
  } catch (...) {
    for (int i = 0; i < session_->workflow.size(); ++i)
      order.append(i);
  }
  const auto names = session_->nodeNames();
  const auto query = ui_->nodeLibraryPanel->findChild<QLineEdit*>("nodeSearch")->text();
  bool rebuild = ui_->nodeLibrary->topLevelItemCount() != order.size();
  for (int row = 0; !rebuild && row < order.size(); ++row) {
    auto* item = ui_->nodeLibrary->topLevelItem(row);
    rebuild = item->data(0, Qt::UserRole).toString() != session_->workflowIds[order[row]] ||
              item->text(0) != names[order[row]];
  }
  if (rebuild)
    ui_->nodeLibrary->clear();
  else
    ui_->nodeLibrary->clearSelection();
  int row = 0;
  for (int i : order) {
    auto* item = rebuild ? new QTreeWidgetItem(ui_->nodeLibrary, {names[i]})
                         : ui_->nodeLibrary->topLevelItem(row);
    ++row;
    item->setData(0, Qt::UserRole, session_->workflowIds.value(i));
    const auto& op = operatorDefinition(session_->workflow[i].algorithm);
    item->setIcon(0, studioIcon(operatorIconName(
                         multiViewInput(session_->workflow[i]) ? Algorithm::StereoImage : op.id)));
    const int source = session_->workflowInputs.value(i, -2);
    item->setToolTip(
        0, QStringLiteral("流程节点 · %1\n类型：%2\n输入：%3")
               .arg(names[i],
                    multiViewInput(session_->workflow[i]) ? QStringLiteral("多视输入") : op.name,
                    source == -1 ? QStringLiteral("原始图像")
                    : source < 0 ? QStringLiteral("未连接")
                                 : names.value(source)));
    item->setHidden(!names[i].contains(query, Qt::CaseInsensitive));
    if (!session_->workflowMode && session_->workflowIds.value(i) == session_->debugNodeId)
      ui_->nodeLibrary->setCurrentItem(item);
  }
  ui_->nodeLibrary->verticalScrollBar()->setValue(scroll);
  ui_->nodeLibraryPanel->setVisible(!session_->workflowMode);
  ui_->operatorsTitle->setText(session_->workflowMode ? QStringLiteral("算子")
                                                      : QStringLiteral("基础算子"));
  if (!session_->workflowMode && !session_->debugNodeId.isEmpty())
    ui_->library->clearSelection();
  else if (!session_->workflowMode) {
    const QSignalBlocker libraryBlock(ui_->library);
    const int basicScroll = ui_->library->verticalScrollBar()->value();
    QTreeWidgetItem* selected = nullptr;
    for (int group = 0; group < ui_->library->topLevelItemCount(); ++group) {
      auto* category = ui_->library->topLevelItem(group);
      if (category == ui_->recentGroup) continue;
      for (int child = 0; child < category->childCount(); ++child)
        if (category->child(child)->data(0, Qt::UserRole).toInt() ==
            int(session_->document.parameters.algorithm))
          selected = category->child(child);
    }
    auto* current = ui_->library->currentItem();
    if (current && current->data(0, Qt::UserRole).isValid() &&
        current->data(0, Qt::UserRole).toInt() == int(session_->document.parameters.algorithm))
      current->setSelected(true);
    else
      ui_->library->setCurrentItem(selected);
    ui_->library->verticalScrollBar()->setValue(basicScroll);
  }
}

bool MainWindow::debugNode(const QString& id) {
  const int index = session_->workflowIds.indexOf(id);
  if (ui_->runQueue.active() || index < 0) return false;
  ++ui_->editNavigation;
  stopExecution();
  storeActive();
  if (!session_->nodeContext()) session_->workbenchParameters = session_->document.parameters;
  session_->debugNodeId = id;
  session_->selectedStep = index;
  if (session_->workflowMode) setWorkflowMode(false);
  session_->document.parameters = session_->workflow[index];
  ui_->roiPurpose->setCurrentIndex(0);
  syncParameters();
  refreshWorkflow();
  refreshContext();
  refreshNodeOutput();
  refreshFilm();
  schedulePreview();
  return true;
}

bool MainWindow::selectBasicOperator(Algorithm tool) {
  if (ui_->runQueue.active() || session_->workflowMode) return false;
  ++ui_->editNavigation;
  stopExecution();
  storeActive();
  if (!session_->nodeContext()) session_->workbenchParameters = session_->document.parameters;
  const bool changed = session_->workbenchParameters.algorithm != tool;
  session_->debugNodeId.clear();
  session_->document.parameters = session_->workbenchParameters;
  session_->document.parameters.algorithm = tool;
  session_->workbenchParameters = session_->document.parameters;
  if (changed && session_->document.hasImage()) setDirty(true);
  if (changed && session_->activeImage >= 0) ++session_->images[session_->activeImage].baseVersion;
  session_->document.roi = session_->effectiveRange().scope == ScopeMode::Manual
                               ? session_->effectiveRange().roi
                               : Roi{};
  syncParameters();
  session_->result =
      session_->activeImage >= 0 && session_->images[session_->activeImage].resultVersion ==
                                        session_->images[session_->activeImage].baseVersion
          ? session_->images[session_->activeImage].result
          : Result{};
  ui_->view->setImage(session_->document.preview, true);
  showResult(session_->result);
  updateRangeView();
  refreshContext();
  refreshFilm();
  updateActions();
  schedulePreview();
  return true;
}

void MainWindow::refreshOperatorSearch() {
  if (ui_->library) {
    const auto* search = findChild<QLineEdit*>("operatorSearch");
    const auto query = search ? search->text() : QString();
    for (int i = 0; i < ui_->library->topLevelItemCount(); ++i) {
      auto* group = ui_->library->topLevelItem(i);
      bool any = false;
      for (int j = 0; j < group->childCount(); ++j) {
        auto* item = group->child(j);
        const auto& op =
            operatorDefinition(static_cast<Algorithm>(item->data(0, Qt::UserRole).toInt()));
        const auto terms = QStringList{item->text(0), op.category, op.description, op.key} +
                           op.bindings + operatorAliases(op.id);
        const bool show =
            (session_->workflowMode ||
             !sourceTool(static_cast<Algorithm>(item->data(0, Qt::UserRole).toInt()))) &&
            terms.join(' ').contains(query.trimmed(), Qt::CaseInsensitive);
        item->setHidden(!show);
        any |= show;
      }
      group->setHidden(!any);
    }
  }
}

void MainWindow::refreshContext() {
  refreshOperatorSearch();
  if (auto* back = findChild<QToolButton*>("returnToWorkflow"))
    back->setVisible(!session_->workflowMode && session_->nodeContext());
  refreshNodeLibrary();
}

bool MainWindow::renameWorkflowNode(const QString& id, const QString& name) {
  const int index = session_->workflowIds.indexOf(id);
  const auto trimmed = name.trimmed();
  const auto base = index >= 0 ? multiViewInput(session_->workflow[index])
                                     ? QStringLiteral("多视输入")
                                     : operatorDefinition(session_->workflow[index].algorithm).name
                               : QString();
  if (ui_->runQueue.active() || index < 0 || trimmed.size() > 60 || trimmed.contains('\n') ||
      trimmed.contains('\r') || trimmed.contains('\t') ||
      (!trimmed.isEmpty() && trimmed != base && !trimmed.startsWith(base + "-")) ||
      trimmed == base + "-")
    return false;
  const auto canonical = trimmed.isEmpty() ? base : trimmed;
  const auto existing = session_->nodeNames();
  for (int i = 0; i < existing.size(); ++i)
    if (i != index && existing[i] == canonical) {
      setOperatorStatus(QStringLiteral("名称已存在"), "error",
                        QStringLiteral("请使用不同的算子后缀"));
      return false;
    }
  EditGuard edit(*this, QStringLiteral("重命名节点"));
  session_->workflowAliases[index] = canonical;
  const auto names = session_->nodeNames();
  const auto order = workflowOrder(
      WorkflowGraphView(session_->workflow, session_->workflowInputs, session_->workflowLinks),
      true);
  for (auto& image : session_->images) {
    auto& output = image.workflowResult;
    output.steps.clear();
    QStringList pipeline;
    for (int i : order)
      if (i < output.nodeOutputs.size() && output.nodeOutputs[i].state != NodeState::Pending) {
        output.steps.append({names[i], output.nodeOutputs[i].algorithmMs});
        pipeline.append(names[i]);
      }
    output.pipeline = pipeline.join(QStringLiteral(" → "));
  }
  refreshWorkflow();
  refreshContext();
  setDirty(true);
  return true;
}

void MainWindow::requestNodeRename(int index) {
  if (index < 0 || index >= session_->workflow.size() || ui_->runQueue.active()) return;
  bool ok = false;
  const auto base = multiViewInput(session_->workflow[index])
                        ? QStringLiteral("多视输入")
                        : operatorDefinition(session_->workflow[index].algorithm).name;
  const auto current = session_->nodeNames()[index];
  const auto name = QInputDialog::getText(
      this, QStringLiteral("重命名流程节点"),
      QStringLiteral("固定算子名称：%1\n后缀（显示为 %1-后缀，留空恢复原名）").arg(base),
      QLineEdit::Normal, current == base ? QString() : current.mid(base.size() + 1), &ok);
  if (ok)
    renameWorkflowNode(session_->workflowIds[index],
                       name.trimmed().isEmpty() ? base : base + "-" + name.trimmed());
}

void MainWindow::normalizeModelOwnership() {
  QSet<QString> nodeModels, basicModels;
  for (const auto& range : session_->sharedRanges)
    nodeModels.insert(range.modelId);
  for (const auto& range : session_->workbenchRanges)
    basicModels.insert(range.modelId);
  for (const auto& image : session_->images) {
    for (const auto& range : image.document.nodeSettings)
      nodeModels.insert(range.modelId);
    for (const auto& range : image.document.workbenchRanges)
      basicModels.insert(range.modelId);
  }
  QHash<QString, QString> copies;
  QVector<ModelResource> separated = session_->models;
  for (auto& model : separated) {
    if (nodeModels.contains(model.id))
      model.independent = false;
    else if (basicModels.contains(model.id))
      model.independent = true;
  }
  for (const auto& model : session_->models) {
    if (!basicModels.contains(model.id) || !nodeModels.contains(model.id)) continue;
    if (separated.size() >= 1024) throw std::runtime_error("独立模板资源过多");
    auto copy = model;
    copy.independent = true;
    copy.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    copies.insert(model.id, copy.id);
    separated.append(copy);
  }
  session_->models = separated;
  auto rebind = [&](QVector<NodeSettings>& ranges) {
    for (auto& range : ranges)
      if (copies.contains(range.modelId)) range.modelId = copies[range.modelId];
  };
  rebind(session_->workbenchRanges);
  for (auto& image : session_->images)
    rebind(image.document.workbenchRanges);
  rebind(session_->document.workbenchRanges);
}

void MainWindow::samplePixel(ImageView* target, int row, int col) {
  if (ui_->spatialView) {
    if (target->pixelSourceAt(row, col) == ImageView::PixelSource::None) {
      target->setPixelSample(row, col, {}, ImageView::PixelSource::None);
      if (auto* legend = session_->workflowMode ? ui_->spatialLegend : ui_->spatialWorkbenchLegend)
        if ((session_->workflowMode ? ui_->spatialChoice : ui_->spatialWorkbenchChoice)
                ->currentData() == "decodeReason")
          legend->setText(QStringLiteral("图像外部"));
      return;
    }
    auto* choice = session_->workflowMode ? ui_->spatialChoice : ui_->spatialWorkbenchChoice;
    auto it = ui_->spatialView->rasters.constFind(choice->currentData().toString());
    if (it == ui_->spatialView->rasters.end()) return;
    const bool base = it->semantic != "intensity" &&
                      target->pixelSourceAt(row, col) == ImageView::PixelSource::Original;
    const auto sampled =
        base ? ui_->spatialView->rasters.constFind(spatialReferenceKey(*ui_->spatialView)) : it;
    if (sampled == ui_->spatialView->rasters.cend() || !sampled->image.CountObj()) {
      target->setPixelSample(row, col, {}, ImageView::PixelSource::None);
      return;
    }
    const auto& image = sampled->image;
    if (row < 0 || col < 0 || row >= image.Height() || col >= image.Width() ||
        !image.GetDomain().TestRegionPoint(row, col)) {
      target->setPixelSample(row, col, {}, ImageView::PixelSource::None);
      return;
    }
    const auto value = pixelText(image, row, col);
    if (value.contains("nan", Qt::CaseInsensitive) || value.contains("inf", Qt::CaseInsensitive))
      target->setPixelSample(row, col, {}, ImageView::PixelSource::None);
    else {
      const auto displayValue = sampled->unit == "m"
                                    ? QString::number(value.toDouble() * 1000, 'g', 8) + " mm"
                                : sampled->semantic == "residual" ? value + " mm"
                                                                  : value;
      target->setPixelSample(
          row, col, displayValue,
          base ? ImageView::PixelSource::Original : ImageView::PixelSource::Processed,
          image.Type());
      if (!base && it.key() == "decodeReason") {
        const auto detail = structuredReasonText(value.toInt());
        for (auto* legend : {ui_->spatialLegend, ui_->spatialWorkbenchLegend}) {
          legend->setText(detail);
          legend->setToolTip(QStringLiteral("原因位掩码 %1：%2").arg(value, detail));
        }
      }
    }
    return;
  }

  if (trainingView() && !viewPinnedElsewhere()) {
    const auto* model = session_->currentModel();
    if (model && model->referenceImage.CountObj())
      target->setPixelSample(row, col, pixelText(model->referenceImage, row, col),
                             target->pixelSourceAt(row, col), model->referenceImage.Type());
    return;
  }
  const auto source = target->pixelSourceAt(row, col);
  const bool rawCompare = session_->workflowMode && target == ui_->nodeView &&
                          target->compareEnabled() && !ui_->compareNodeInput;
  const auto& raw = session_->nodeContext()
                        ? source == ImageView::PixelSource::Processed ? ui_->nodeProcessedImage
                          : !rawCompare && ui_->nodeInputDomain.contains(QPointF(col, row))
                              ? ui_->nodeInputImage
                              : session_->document.image
                    : source == ImageView::PixelSource::Processed ? session_->result.outputImage
                                                                  : session_->document.image;
  if (source == ImageView::PixelSource::None || !raw.CountObj())
    target->setPixelSample(row, col, {}, ImageView::PixelSource::None);
  else
    target->setPixelSample(row, col, pixelText(raw, row, col),
                           session_->workflowMode && target->compareEnabled() &&
                                   ui_->compareNodeInput &&
                                   source == ImageView::PixelSource::Original
                               ? ImageView::PixelSource::Input
                               : source,
                           raw.Type());
}
}  // namespace workbench
