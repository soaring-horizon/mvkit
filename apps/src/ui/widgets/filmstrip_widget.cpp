// Copyright 2026 MVKit contributors
// SPDX-License-Identifier: Apache-2.0
#include "ui/widgets/filmstrip_widget.hpp"

#include <QComboBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QMenu>
#include <QPushButton>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QTimer>
#include <QVBoxLayout>
#include <algorithm>

#include "ui/style/appearance.hpp"
#include "ui/widgets/add_data_button.hpp"
#include "ui/widgets/filmstrip_scroll.hpp"

namespace workbench {

FilmstripWidget::FilmstripWidget(QWidget* parent) : QWidget(parent) {
  setObjectName("filmstrip");
  auto* filmLayout = new QVBoxLayout(this);
  filmLayout->setContentsMargins(10, 6, 10, 6);
  filmLayout->setSpacing(5);

  auto* head = new QHBoxLayout;
  auto* label = new QLabel(QStringLiteral("数据资源"), this);
  label->setObjectName("dataResourceTitle");
  head->addWidget(label);

  countLabel_ = new QLabel(this);
  countLabel_->setObjectName("imageCount");
  head->addWidget(countLabel_);

  trackChoice_ = new QComboBox(this);
  trackChoice_->setObjectName("inputTrackChoice");
  trackChoice_->setMaximumWidth(280);
  trackChoice_->setMinimumWidth(120);
  trackChoice_->setSizeAdjustPolicy(QComboBox::AdjustToContents);
  head->addWidget(trackChoice_);
  connect(trackChoice_, QOverload<int>::of(&QComboBox::activated), this,
          &FilmstripWidget::trackActivated);

  head->addStretch();

  for (bool selected : {true, false}) {
    auto* button =
        new QPushButton(studioIcon(selected ? "check-all" : "selection-clear"), QString(), this);
    const auto selectionTitle = selected ? QStringLiteral("全选") : QStringLiteral("清除选择");
    button->setToolTip(selectionTitle);
    button->setAccessibleName(selectionTitle);
    button->setFixedSize(36, 32);
    button->setObjectName(selected ? "selectAllImages" : "deselectAllImages");
    head->addWidget(button);
    connect(button, &QPushButton::clicked, this, [this, selected] {
      emit selectAllRequested(selected);
    });
  }

  auto* add = new AddDataButton(this);
  auto* remove = new QPushButton(studioIcon("minus"), QString(), this);
  auto* clear = new QPushButton(studioIcon("trash"), QString(), this);
  add->setObjectName("addImagesButton");
  remove->setObjectName("removeImagesButton");
  clear->setObjectName("clearImagesButton");
  add->setToolTip(QStringLiteral("添加图像；右下角选择其他数据类型"));
  add->setAccessibleName(QStringLiteral("添加图像"));
  remove->setToolTip(QStringLiteral("移除当前轨的选中数据"));
  remove->setAccessibleName(QStringLiteral("移除当前轨的选中数据"));
  clear->setToolTip(QStringLiteral("清空当前输入轨"));
  clear->setAccessibleName(QStringLiteral("清空当前输入轨"));
  for (QPushButton* button : {static_cast<QPushButton*>(add), remove, clear}) {
    button->setFixedSize(36, 32);
  }
  head->addWidget(add);

  auto* resourceManager = new QPushButton(studioIcon("layers"), QString(), this);
  resourceManager->setToolTip(QStringLiteral("资源管理"));
  resourceManager->setAccessibleName(QStringLiteral("资源管理"));
  resourceManager->setFixedSize(36, 32);
  resourceManager->setObjectName("resourceManagerButton");
  connect(resourceManager, &QPushButton::clicked, this, &FilmstripWidget::resourceManagerRequested);

  head->addWidget(remove);
  head->addWidget(clear);
  head->addWidget(resourceManager);
  filmLayout->addLayout(head);

  scrollArea_ = new FilmstripScroll(this);
  scrollArea_->setObjectName("filmstripScroll");
  scrollArea_->setWidgetResizable(true);
  scrollArea_->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
  scrollArea_->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
  scrollArea_->horizontalScrollBar()->setSingleStep(cardStride);
  connect(scrollArea_->horizontalScrollBar(), &QScrollBar::valueChanged, this,
          &FilmstripWidget::checkVisibleWindow);
  connect(scrollArea_->horizontalScrollBar(), &QScrollBar::rangeChanged, this,
          &FilmstripWidget::checkVisibleWindow);
  scrollArea_->setFixedHeight(106);
  filmLayout->addWidget(scrollArea_);

  addDataMenu_ = new QMenu(add);
  addDataMenu_->setObjectName("addDataMenu");
  add->setDataMenu(addDataMenu_);

  connect(remove, &QPushButton::clicked, this, [this] {
    emit removeRequested(false);
  });
  connect(clear, &QPushButton::clicked, this, [this] {
    emit removeRequested(true);
  });
}

QWidget* FilmstripWidget::cardContents() const {
  return scrollArea_->widget();
}

FilmstripWidget::CardRange FilmstripWidget::prepareCards(int sampleCount,
                                                         const QString& activeSampleId,
                                                         int activeSlot) {
  sampleCount_ = sampleCount;
  auto* bar = scrollArea_->horizontalScrollBar();
  const QSignalBlocker block(bar);
  const int page = std::max(1, scrollArea_->viewport()->width());
  const int minimumWidth = int(
      std::clamp(qint64(sampleCount) * cardStride - cardGap, qint64(0), qint64(QWIDGETSIZE_MAX)));
  const int width = std::max(page, minimumWidth);
  const int maximum = width - page;
  int scroll = std::min(bar->value(), maximum);
  if (activeSampleId_ != activeSampleId && activeSlot >= 0) {
    const int left = activeSlot * cardStride;
    const int right = left + cardWidth;
    if (left < scroll)
      scroll = std::max(0, left - cardGap);
    else if (right > scroll + page)
      scroll = std::min(maximum, right - page + cardGap);
  }
  activeSampleId_ = activeSampleId;

  auto* contents = cardContents();
  if (!contents) {
    contents = new QWidget;
    scrollArea_->setWidget(contents);
  }
  delete contents->layout();
  // Reuse the scroll area and replace only the cards in the rendered range.
  const auto previous = contents->findChildren<QWidget*>(QString(), Qt::FindDirectChildrenOnly);
  for (auto* child : previous) {
    child->hide();
    child->setParent(nullptr);
    child->deleteLater();
  }
  contents->setMinimumSize(minimumWidth, cardHeight);
  contents->resize(width, cardHeight);
  bar->setRange(0, maximum);
  bar->setPageStep(page);
  bar->setValue(scroll);
  renderedRange_ = visibleRange();
  return renderedRange_;
}

FilmstripWidget::CardRange FilmstripWidget::visibleRange() const {
  constexpr int virtualizationThreshold = 64;
  constexpr int extraCards = 2;
  if (sampleCount_ <= virtualizationThreshold) return {0, sampleCount_};
  const int scroll = scrollArea_->horizontalScrollBar()->value();
  const int page = std::max(1, scrollArea_->viewport()->width());
  return {std::max(0, scroll / cardStride - extraCards),
          std::min(sampleCount_, (scroll + page + cardStride - 1) / cardStride + extraCards)};
}

void FilmstripWidget::checkVisibleWindow() {
  if (refreshPending_ || visibleRange() == renderedRange_) return;
  refreshPending_ = true;
  QTimer::singleShot(0, this, [this] {
    refreshPending_ = false;
    if (visibleRange() != renderedRange_) emit visibleWindowInvalidated();
  });
}

}  // namespace workbench
