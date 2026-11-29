// Copyright 2026 MVKit contributors
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <QString>
#include <QWidget>

class QComboBox;
class QLabel;
class QMenu;
class QScrollArea;

namespace workbench {

class FilmstripWidget final : public QWidget {
  Q_OBJECT
  static constexpr int cardGap = 7;

 public:
  static constexpr int cardWidth = 112;
  static constexpr int cardHeight = 92;
  static constexpr int cardStride = cardWidth + cardGap;

  struct CardRange {
    int first = 0;
    int last = 0;
    bool operator==(const CardRange&) const = default;
  };

  explicit FilmstripWidget(QWidget* parent = nullptr);

  QLabel* countLabel() const { return countLabel_; }

  QComboBox* trackChoice() const { return trackChoice_; }

  QMenu* addDataMenu() const { return addDataMenu_; }

  QWidget* cardContents() const;
  CardRange prepareCards(int sampleCount, const QString& activeSampleId, int activeSlot);

 signals:
  void trackActivated(int row);
  void selectAllRequested(bool selected);
  void removeRequested(bool clearAll);
  void resourceManagerRequested();
  void visibleWindowInvalidated();

 private:
  CardRange visibleRange() const;
  void checkVisibleWindow();

  QLabel* countLabel_ = nullptr;
  QComboBox* trackChoice_ = nullptr;
  QScrollArea* scrollArea_ = nullptr;
  QMenu* addDataMenu_ = nullptr;
  int sampleCount_ = 0;
  QString activeSampleId_;
  CardRange renderedRange_;
  bool refreshPending_ = false;
};

}  // namespace workbench
