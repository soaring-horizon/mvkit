// Copyright 2026 MVKit contributors
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <QDialog>
#include <QPair>
#include <QStringList>
#include <QVector>
#include <optional>

class QComboBox;

namespace workbench {

class InputMergeDialog final : public QDialog {
  Q_OBJECT
 public:
  InputMergeDialog(const QStringList& sourceLabels,
                   const QVector<QPair<int, QString>>& targetCandidates, QWidget* parent = nullptr);

  QVector<int> selectedDestinations() const;

  static std::optional<QVector<int>> prompt(QWidget* parent, const QStringList& sourceLabels,
                                            const QVector<QPair<int, QString>>& targetCandidates);

 private:
  QVector<QComboBox*> choices_;
};

}  // namespace workbench
