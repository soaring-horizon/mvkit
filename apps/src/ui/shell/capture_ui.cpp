// Copyright 2026 MVKit contributors
// SPDX-License-Identifier: Apache-2.0
#include "ui/shell/main_window.hpp"
#include "ui/shell/shell_state.hpp"
#include "ui/views/image_view.hpp"
#include "ui/widgets/basic_parameter_panel.hpp"
#include "ui/widgets/filmstrip_widget.hpp"
#include "model/spatial_data.hpp"

#include <QAction>
#include <QCryptographicHash>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QHeaderView>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QJsonArray>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QSaveFile>
#include <QSet>
#include <QTableWidget>
#include <QTimer>
#include <QUuid>
#include <QVBoxLayout>
#include <cmath>

#include "io/capture_resources.hpp"
#include "operators/spatial_operators.hpp"

namespace workbench {
bool MainWindow::renameCapture(int index, const QString& name) {
  if (busy() || index < 0 || index >= session_->images.size()) return false;
  return guard(QStringLiteral("重命名采集组"), [&] {
    const auto text = name.trimmed();
    if (text.isEmpty() || text.size() > 80) throw std::runtime_error("采集组名称须为 1–80 个字符");
    EditGuard edit(*this, QStringLiteral("重命名采集组"));
    if (session_->images[index].document.captureId.isEmpty())
      session_->images[index].document.captureId = session_->images[index].id;
    session_->images[index].document.captureName = text;
    if (index == session_->activeImage)
      session_->document.captureId = session_->images[index].document.captureId;
    if (index == session_->activeImage) session_->document.captureName = text;
    setDirty(true);
    refreshFilm();
  });
}

bool MainWindow::replaceStereoCalibration(const QVector<int>& indices, const QString& path) {
  if (busy() || indices.isEmpty()) return false;
  return guard(QStringLiteral("替换双目标定"), [&] {
    const auto bytes = readStereoCalibration(path);
    for (int index : indices) {
      if (index < 0 || index >= session_->images.size() ||
          session_->images[index].document.captureId.isEmpty())
        throw std::runtime_error("请选择有效双目采集组");
      validateStereoCapture(session_->images[index].document, bytes);
    }
    EditGuard edit(*this, QStringLiteral("替换双目标定"));
    storeActive();
    for (int index : QSet<int>(indices.begin(), indices.end())) {
      auto& resource = session_->images[index];
      resource.document.stereoArtifact = bytes;
      resource.document.stereoName = QFileInfo(path).completeBaseName();
      resource.result = {};
      resource.workflowResult = {};
      resource.deliveryResult = {};
      resource.deliveryUtc.clear();
      ++resource.version;
      ++resource.baseVersion;
      if (index == session_->activeImage) {
        session_->document.stereoArtifact = bytes;
        session_->document.stereoName = resource.document.stereoName;
      }
    }
    if (indices.contains(session_->activeImage)) {
      session_->result = {};
      invalidate();
    }
    setDirty(true);
    refreshFilm();
  });
}

void MainWindow::showCaptureManager() {
  showResourceManager();
}
}  // namespace workbench
