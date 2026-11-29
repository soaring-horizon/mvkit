// Copyright 2026 MVKit contributors
// SPDX-License-Identifier: Apache-2.0
#include "ui/shell/main_window.hpp"
#include "ui/shell/shell_state.hpp"
#include "ui/views/image_view.hpp"
#include "ui/widgets/basic_parameter_panel.hpp"
#include "ui/widgets/filmstrip_widget.hpp"
#include "ui/style/appearance.hpp"
#include "ui/style/operator_icons.hpp"
#include <QSet>
#include <QAction>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFileInfo>
#include <QLabel>
#include <QPushButton>
#include <QScopedValueRollback>
#include <QSignalBlocker>
#include <QTableWidget>
#include <QVBoxLayout>
#include <QHeaderView>
#include <algorithm>
#include <QUuid>
#include "ui/views/image_view.hpp"
#include "model/sample_inputs.hpp"
#include "model/sample_edit.hpp"
#include "ui/dialogs/input_merge_dialog.hpp"
#include <stdexcept>

#include "model/input_data.hpp"

namespace workbench {
bool MainWindow::confirmInputMerge(int source, int target) {
  try {
    if (source < 0 || target < 0) return true;
    auto component = [&](int seed) {
      QSet<int> found{seed};
      QVector<int> todo{seed};
      for (int q = 0; q < todo.size(); ++q)
        for (int n = 0; n < session_->workflow.size(); ++n)
          if (!found.contains(n) && (session_->workflowLinks.value(todo[q]).contains(n) ||
                                     session_->workflowLinks.value(n).contains(todo[q]))) {
            found.insert(n);
            todo.append(n);
          }
      return found;
    };
    const auto from = component(source), to = component(target);
    if (from.contains(target)) return true;
    QStringList sourceKeys, targetKeys;
    for (int node : from)
      if (sourceTool(session_->workflow[node].algorithm))
        sourceKeys << session_->workflow[node].options.value("binding").toString();
    for (int node : to)
      if (sourceTool(session_->workflow[node].algorithm))
        targetKeys << session_->workflow[node].options.value("binding").toString();
    if (sourceKeys.isEmpty() || targetKeys.isEmpty()) return true;
    QVector<int> sourceRows, targetRows;
    for (int row = 0; row < session_->images.size(); ++row) {
      const auto& d =
          row == session_->activeImage ? session_->document : session_->images[row].document;
      for (const auto& key : sourceKeys)
        if (d.sourceInputs.contains(key)) {
          sourceRows.append(row);
          break;
        }
      for (const auto& key : targetKeys)
        if (d.sourceInputs.contains(key)) {
          targetRows.append(row);
          break;
        }
    }
    if (sourceRows.isEmpty() || targetRows.isEmpty()) return true;
    QVector<int> unpaired;
    for (int row : sourceRows)
      if (!targetRows.contains(row)) unpaired.append(row);
    if (unpaired.isEmpty()) return true;

    auto sampleLabel = [](const Document& d) {
      return d.captureName.isEmpty() ? QFileInfo(d.imagePath).fileName() : d.captureName;
    };
    QStringList sourceLabels;
    for (int row : unpaired) {
      sourceLabels.append(sampleLabel(
          row == session_->activeImage ? session_->document : session_->images[row].document));
    }
    QVector<QPair<int, QString>> targetCandidates;
    for (int row : targetRows) {
      targetCandidates.append(
          {row, sampleLabel(row == session_->activeImage ? session_->document
                                                         : session_->images[row].document)});
    }
    const auto selected = InputMergeDialog::prompt(this, sourceLabels, targetCandidates);
    if (!selected) return false;

    storeActive();
    QVector<QPair<int, Document>> staged;
    QSet<int> used;
    QVector<int> consumed;
    for (int r = 0; r < selected->size(); ++r) {
      const int destination = (*selected)[r];
      if (destination < 0) continue;
      if (used.contains(destination))
        throw std::runtime_error("同一个目标数据不能关联多条来源，请重新选择");
      used.insert(destination);
      auto dest = session_->images[destination].document,
           origin = session_->images[unpaired[r]].document;
      for (const auto& key : sourceKeys)
        if (origin.sourceInputs.contains(key)) {
          dest = withSampleInput(dest, session_->workflow, key, origin.sourceInputs[key]);
          origin.sourceInputs.remove(key);
        }
      for (int node : from)
        if (node < origin.nodeSettings.size() && node < dest.nodeSettings.size()) {
          dest.nodeSettings[node] = origin.nodeSettings[node];
          dest.rangeOverrides[node] = origin.rangeOverrides.value(node);
        }
      staged.append({destination, dest});
      staged.append({unpaired[r], origin});
      if (origin.sourceInputs.isEmpty()) consumed.append(unpaired[r]);
    }
    EditGuard edit(*this, QStringLiteral("关联输入数据"));
    for (auto& item : staged) {
      session_->images[item.first].document = std::move(item.second);
      ++session_->images[item.first].version;
      ++session_->images[item.first].baseVersion;
    }
    std::sort(consumed.begin(), consumed.end(), std::greater<int>());
    for (int row : consumed)
      session_->images.remove(row);
    if (!staged.isEmpty()) {
      session_->activeImage = -1;
      if (!session_->images.isEmpty()) activateImage(0);
      setDirty(true);
    }
    return true;
  } catch (const std::exception& e) {
    setOperatorStatus(QStringLiteral("关联未完成"), "error", QString::fromUtf8(e.what()));
    return false;
  }
}

void MainWindow::syncInputTrack() {
  if (session_->syncingInputTrack) return;
  const QScopedValueRollback<bool> guard(session_->syncingInputTrack, true);
  const int input = session_->activeInputNode();
  if (input >= 0) {
    session_->activeInputKey = session_->workflow[input].options.value("binding").toString();
    for (int node : session_->inputGroupNodes())
      session_->preferredInputs[session_->workflowIds.value(node)] = session_->activeInputKey;
  } else {
    session_->activeInputKey.clear();
  }
  if (ui_->filmstrip->trackChoice()) {
    QSignalBlocker block(ui_->filmstrip->trackChoice());
    ui_->filmstrip->trackChoice()->clear();
    const auto names = session_->nodeNames();
    for (int i = 0; i < session_->workflow.size(); ++i) {
      if (!sourceTool(session_->workflow[i].algorithm)) continue;
      const auto& p = session_->workflow[i];
      const auto binding = p.options["binding"].toString();
      int samples = 0;
      for (int row = 0; row < session_->images.size(); ++row) {
        const auto& doc =
            row == session_->activeImage ? session_->document : session_->images[row].document;
        if (!resolveSourceData(doc, binding).frames.isEmpty()) ++samples;
      }
      const auto type = xyzInput(p)                               ? QStringLiteral("XYZ")
                        : multiViewInput(p)                       ? QStringLiteral("多视")
                        : p.algorithm == Algorithm::SequenceInput ? QStringLiteral("序列")
                                                                  : QStringLiteral("单图");
      const auto iconKind = multiViewInput(p) ? Algorithm::StereoImage : p.algorithm;
      ui_->filmstrip->trackChoice()->addItem(
          studioIcon(operatorIconName(iconKind)),
          QStringLiteral("%1 · %2 · %3 项").arg(names[i], type).arg(samples), i);
      ui_->filmstrip->trackChoice()->setItemData(ui_->filmstrip->trackChoice()->count() - 1,
                                                 names[i] + "\n" + binding, Qt::ToolTipRole);
    }
    ui_->filmstrip->trackChoice()->setCurrentIndex(ui_->filmstrip->trackChoice()->findData(input));
    ui_->filmstrip->trackChoice()->setVisible(ui_->filmstrip->trackChoice()->count() > 0);
    ui_->filmstrip->trackChoice()->setToolTip(input < 0 ? QStringLiteral("选择输入轨")
                                                        : QStringLiteral("数据资源 · ") +
                                                              names.value(input));
    if (auto* label = findChild<QLabel*>("dataResourceTitle")) label->show();
  }
  const auto visible = session_->trackSamples();
  if (input >= 0 && !visible.isEmpty() &&
      !session_->trackSamples(true).contains(session_->activeImage) && !ui_->runQueue.active() &&
      !ui_->execution.busy()) {
    activateImage(visible.first());
  }
  refreshFilm();
  updateActions();
}

bool MainWindow::importSourceSamples(const QVector<SourceData>& cells, const QStringList& names) {
  const int input = session_->activeInputNode();
  if (input < 0 || cells.isEmpty() || cells.size() != names.size()) return false;
  const auto p = session_->workflow[input];
  const auto key = p.options.value("binding").toString();
  for (const auto& cell : cells)
    if (cell.frames.isEmpty() || cell.sequence != (p.algorithm == Algorithm::SequenceInput) ||
        !cell.views.isEmpty() != multiViewInput(p))
      throw std::runtime_error("添加的数据类型与当前输入轨不匹配");
  QVector<int> targets(cells.size(), -1);
  QVector<int> groupSources;
  for (int node : session_->inputGroupNodes())
    if (sourceTool(session_->workflow[node].algorithm)) groupSources.append(node);
  const auto existing = session_->trackSamples(true);
  if (groupSources.size() > 1 && !existing.isEmpty()) {
    QDialog plan(this);
    plan.setObjectName("inputImportPlan");
    plan.setWindowTitle(QStringLiteral("确认输入与数据配对"));
    plan.resize(720, 440);
    QVBoxLayout layout(&plan);
    QLabel note(QStringLiteral("添加到：%1。按数据身份明确配对；其他输入保持，不自动拼接不同流程。")
                    .arg(session_->nodeNames().value(input)));
    note.setWordWrap(true);
    layout.addWidget(&note);
    QComboBox mode;
    mode.setObjectName("inputImportMode");
    mode.addItems({QStringLiteral("新增数据"), QStringLiteral("补充已有数据")});
    layout.addWidget(&mode);
    QTableWidget table(cells.size(), 2);
    table.setObjectName("inputImportMapping");
    table.setHorizontalHeaderLabels({QStringLiteral("输入数据"), QStringLiteral("目标数据")});
    table.horizontalHeader()->setStretchLastSection(true);
    table.setColumnWidth(0, 310);
    table.setEditTriggers(QAbstractItemView::NoEditTriggers);
    layout.addWidget(&table);
    QVector<QComboBox*> choices;
    for (int r = 0; r < cells.size(); ++r) {
      auto* item = new QTableWidgetItem(names[r]);
      item->setToolTip(cells[r].paths.join('\n'));
      table.setItem(r, 0, item);
      auto* choice = new QComboBox(&table);
      choice->addItem(QStringLiteral("新数据"), -1);
      for (int index : existing) {
        const auto& d =
            index == session_->activeImage ? session_->document : session_->images[index].document;
        choice->addItem(d.captureName.isEmpty() ? QFileInfo(d.imagePath).fileName() : d.captureName,
                        index);
      }
      table.setCellWidget(r, 1, choice);
      choices.append(choice);
    }
    connect(&mode, QOverload<int>::of(&QComboBox::currentIndexChanged), &plan, [&](int m) {
      QVector<int> missing;
      for (int index : existing) {
        const auto& d =
            index == session_->activeImage ? session_->document : session_->images[index].document;
        if (!d.sourceInputs.contains(key) || d.sourceInputs[key].frames.isEmpty())
          missing.append(index);
      }
      for (int r = 0; r < choices.size(); ++r)
        choices[r]->setCurrentIndex(m && r < missing.size() ? choices[r]->findData(missing[r]) : 0);
    });
    QDialogButtonBox buttons(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    buttons.button(QDialogButtonBox::Ok)->setText(QStringLiteral("确认添加"));
    buttons.button(QDialogButtonBox::Cancel)->setText(QStringLiteral("取消"));
    layout.addWidget(&buttons);
    connect(&buttons, &QDialogButtonBox::accepted, &plan, &QDialog::accept);
    connect(&buttons, &QDialogButtonBox::rejected, &plan, &QDialog::reject);
    if (plan.exec() != QDialog::Accepted) return false;
    QSet<int> used;
    for (int r = 0; r < choices.size(); ++r) {
      targets[r] = choices[r]->currentData().toInt();
      if (targets[r] >= 0) {
        if (used.contains(targets[r]))
          throw std::runtime_error("不能将多条输入覆盖到同一个数据，请重新配对");
        used.insert(targets[r]);
      }
    }
  }
  storeActive();
  QVector<Document> staged;
  for (int r = 0; r < cells.size(); ++r) {
    Document d = targets[r] >= 0 ? session_->images[targets[r]].document : Document();
    if (targets[r] < 0) {
      d.parameters = session_->workbenchParameters;
      d.captureId = QUuid::createUuid().toString(QUuid::WithoutBraces);
      d.captureName = names[r];
      d.image = cells[r].frames.first();
      d.imagePath = cells[r].paths.first();
      d.pixelKey = cells[r].keys.first();
      d.preview = makePreview(d.image).image;
      d.coordinateFrame = d.imagePath;
      d.nodeSettings.resize(session_->workflow.size());
      d.rangeOverrides.fill(false, session_->workflow.size());
      d.sourceInputs.insert(key, cells[r]);
    }
    staged.append(withSampleInput(d, session_->workflow, key, cells[r]));
  }
  EditGuard edit(*this, QStringLiteral("添加输入数据"));
  int first = -1;
  for (int r = 0; r < staged.size(); ++r) {
    if (targets[r] >= 0) {
      auto& item = session_->images[targets[r]];
      item.document = std::move(staged[r]);
      ++item.version;
      ++item.baseVersion;
    } else {
      const auto id = staged[r].captureId;
      session_->images.append({id, std::move(staged[r]), {}, 0, true});
      targets[r] = session_->images.size() - 1;
    }
    if (first < 0) first = targets[r];
  }
  session_->activeImage = -1;
  activateImage(first);
  setDirty(true);
  refreshFilm();
  updateActions();
  return true;
}

void MainWindow::deleteManagedSamples(const QVector<int>& rows) {
  if (busy() || rows.isEmpty()) return;
  EditGuard edit(*this, QStringLiteral("删除完整数据"));
  storeActive();
  auto ordered = rows;
  std::sort(ordered.begin(), ordered.end(), std::greater<int>());
  for (int row : ordered)
    if (row >= 0 && row < session_->images.size()) session_->images.remove(row);
  session_->activeImage = -1;
  if (!session_->images.isEmpty())
    activateImage(0);
  else {
    const auto parameters = session_->document.parameters;
    session_->document = {};
    session_->document.parameters = parameters;
    ui_->view->setImage({});
    ui_->nodeView->setImage({});
    session_->result = {};
  }
  setDirty(true);
  syncInputTrack();
  updateActions();
}

bool MainWindow::setSampleInput(int sample, const QString& binding, const QStringList& paths,
                                bool sequence) {
  if (busy() || sample < 0 || sample >= session_->images.size()) return false;
  bool applied = false;
  const bool loaded = guard(
      QStringLiteral("配置数据输入"),
      [&] {
        SourceData cell;
        cell.sequence = sequence;
        if (!paths.isEmpty())
          loadResources(QStringLiteral("读取数据输入及校验帧…"),
                        [&cell, paths, sequence](const std::atomic_bool& cancelled) {
                          cell = loadSourceData(paths, sequence, &cancelled);
                        });
        applied = setSampleInputs({sample}, binding, cell);
      },
      true);
  return loaded && applied;
}

bool MainWindow::setSampleInputs(const QVector<int>& samples, const QString& binding,
                                 const SourceData& sourceCell) {
  if (busy() || samples.isEmpty()) return false;
  return guard(
      QStringLiteral("配置数据输入"),
      [&] {
        QVector<QPair<int, Document>> staged;
        for (int sample : QSet<int>(samples.begin(), samples.end())) {
          if (sample < 0 || sample >= session_->images.size())
            throw std::runtime_error("请选择有效数据");
          auto original = sample == session_->activeImage ? session_->document
                                                          : session_->images[sample].document;
          if (sample == session_->activeImage && session_->nodeContext())
            original.parameters = session_->workbenchParameters;
          staged.append(
              {sample, withSampleInput(original, session_->workflow, binding, sourceCell)});
        }
        EditGuard edit(*this, samples.size() == 1 ? QStringLiteral("配置数据输入")
                                                  : QStringLiteral("批量配置数据输入"));
        storeActive();
        for (auto& replacement : staged) {
          auto& resource = session_->images[replacement.first];
          resource.document = std::move(replacement.second);
          if (resource.document.captureId.isEmpty()) resource.document.captureId = resource.id;
          ++resource.version;
          ++resource.baseVersion;
        }
        const bool active = samples.contains(session_->activeImage);
        if (active) {
          const auto parameters = session_->document.parameters;
          session_->document = session_->images[session_->activeImage].document;
          session_->document.parameters = parameters;
          ui_->view->setImage(session_->document.preview, true);
          ui_->nodeView->setImage(session_->document.preview, true);
          invalidate();
        }
        setDirty(true);
        syncInputTrack();
        refreshProperties();
        if (active) schedulePreview();
      },
      true);
}

void MainWindow::showSampleInputs() {
  showResourceManager(sourceTool(session_->document.parameters.algorithm)
                          ? session_->document.parameters.options.value("binding").toString()
                          : QString());
}
}  // namespace workbench
