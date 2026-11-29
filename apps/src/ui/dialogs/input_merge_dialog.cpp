// Copyright 2026 MVKit contributors
// SPDX-License-Identifier: Apache-2.0
#include "ui/dialogs/input_merge_dialog.hpp"

#include <QAbstractItemView>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QHeaderView>
#include <QLabel>
#include <QPushButton>
#include <QTableWidget>
#include <QVBoxLayout>

namespace workbench {

InputMergeDialog::InputMergeDialog(const QStringList& sourceLabels,
                                   const QVector<QPair<int, QString>>& targetCandidates,
                                   QWidget* parent)
    : QDialog(parent) {
  setObjectName("inputMergePlan");
  setWindowTitle(QStringLiteral("确认流程与数据关联"));
  resize(720, 440);

  auto* layout = new QVBoxLayout(this);
  auto* note = new QLabel(
      QStringLiteral("连线将联合两个输入组。请选择属于同一工件的数据；不关联的行保留，运行时明确"
                     "报告缺项，不会按序号自动拼接。"),
      this);
  note->setWordWrap(true);
  layout->addWidget(note);

  auto* table = new QTableWidget(sourceLabels.size(), 2, this);
  table->setObjectName("inputMergeMapping");
  table->setHorizontalHeaderLabels({QStringLiteral("来源数据"), QStringLiteral("关联到目标数据")});
  table->horizontalHeader()->setStretchLastSection(true);
  table->setColumnWidth(0, 300);
  table->setEditTriggers(QAbstractItemView::NoEditTriggers);
  layout->addWidget(table);

  choices_.reserve(sourceLabels.size());
  for (int r = 0; r < sourceLabels.size(); ++r) {
    table->setItem(r, 0, new QTableWidgetItem(sourceLabels[r]));
    auto* choice = new QComboBox(table);
    choice->addItem(QStringLiteral("不关联，保留待配对数据"), -1);
    for (const auto& candidate : targetCandidates) {
      choice->addItem(candidate.second, candidate.first);
    }
    table->setCellWidget(r, 1, choice);
    choices_.append(choice);
  }

  auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
  buttons->button(QDialogButtonBox::Ok)->setText(QStringLiteral("确认连接"));
  buttons->button(QDialogButtonBox::Cancel)->setText(QStringLiteral("取消"));
  layout->addWidget(buttons);

  connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
  connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
}

QVector<int> InputMergeDialog::selectedDestinations() const {
  QVector<int> result;
  result.reserve(choices_.size());
  for (auto* choice : choices_) {
    result.append(choice->currentData().toInt());
  }
  return result;
}

std::optional<QVector<int>> InputMergeDialog::prompt(
    QWidget* parent, const QStringList& sourceLabels,
    const QVector<QPair<int, QString>>& targetCandidates) {
  InputMergeDialog dialog(sourceLabels, targetCandidates, parent);
  if (dialog.exec() != QDialog::Accepted) return std::nullopt;
  return dialog.selectedDestinations();
}

}  // namespace workbench
