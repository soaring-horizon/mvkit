// Copyright 2026 MVKit contributors
// SPDX-License-Identifier: Apache-2.0
#include "ui/shell/main_window.hpp"
#include "ui/shell/shell_state.hpp"
#include "ui/views/image_view.hpp"
#include "ui/widgets/basic_parameter_panel.hpp"
#include "ui/widgets/filmstrip_widget.hpp"

#include <QAction>
#include <QComboBox>
#include <QDataStream>
#include <QDateTime>
#include <QJsonDocument>
#include <QScopedValueRollback>
#include <QSignalBlocker>
#include <QTabBar>
#include <QUndoCommand>
#include <QUndoStack>
#include <exception>
#include <algorithm>

#include "ui/views/workflow_view.hpp"

#include "io/document_json.hpp"
#include "operators/range_model.hpp"

namespace workbench {
MainWindow::~MainWindow() {
  // QUndoStack::clear emits index/clean changes. Run it while the document
  // members still exist, before QObject starts destroying child widgets.
  ui_->restoringEdit = true;
  ui_->nodeMoveEdit.reset();
  if (ui_->editHistory) {
    ui_->editHistory->disconnect(this);
    ui_->editHistory->clear();
  }
}

namespace {
void parameters(QDataStream& out, const Parameters& p) {
  out << int(p.algorithm) << p.minimum << p.maximum << p.opening << p.minimumArea << p.sigma
      << p.edgeLow << p.edgeHigh << p.filter << p.mask << p.gray << p.templatePath << p.score
      << p.matches << p.angleStart << p.angleExtent << p.options << p.calibrationName
      << p.calibrationConfig << p.calibrationArtifact;
}

void ranges(QDataStream& out, const QVector<NodeSettings>& values) {
  out << values.size();
  for (const auto& value : values)
    out << QJsonDocument(nodeSettingsJson(value)).toJson(QJsonDocument::Compact);
}

void configuration(QDataStream& out, const Document& d) {
  out << d.imagePath << d.pixelKey << d.preview.cacheKey() << d.captureId << d.rightPath
      << d.rightPixelKey << d.stereoArtifact << d.captureName << d.stereoName << d.structuredPaths
      << d.structuredKeys << d.structuredModel;
  for (auto it = d.sourceInputs.begin(); it != d.sourceInputs.end(); ++it)
    out << it.key() << it->sequence << it->views << it->paths << it->keys;
  parameters(out, d.parameters);
  ranges(out, d.nodeSettings);
  ranges(out, d.workbenchRanges);
  out << d.rangeOverrides << d.workbenchOverrides;
}
}  // namespace

class StudioEditCommand final : public QUndoCommand {
 public:
  StudioEditCommand(MainWindow& owner, std::shared_ptr<EditState> before,
                    std::shared_ptr<EditState> after, const QString& text, const QString& merge)
      : QUndoCommand(text),
        owner_(owner),
        before_(std::move(before)),
        after_(std::move(after)),
        merge_(merge),
        time_(QDateTime::currentMSecsSinceEpoch()) {}

  int id() const override { return merge_.isEmpty() ? -1 : 1; }

  bool mergeWith(const QUndoCommand* command) override {
    const auto* next = dynamic_cast<const StudioEditCommand*>(command);
    if (!next || merge_ != next->merge_ || next->time_ - time_ > 800 ||
        after_->key != next->before_->key)
      return false;
    after_ = next->after_;
    time_ = next->time_;
    setObsolete(before_->key == after_->key);
    return true;
  }

  void undo() override { owner_.restoreEditState(*before_); }

  void redo() override {
    if (firstRedo_)
      firstRedo_ = false;  // The edit is already applied.
    else
      owner_.restoreEditState(*after_);
  }

 private:
  MainWindow& owner_;
  std::shared_ptr<EditState> before_, after_;
  QString merge_;
  qint64 time_;
  bool firstRedo_ = true;
};

EditGuard::EditGuard(MainWindow& owner, const QString& text, const QString& merge)
    : owner_(owner), text_(text), merge_(merge) {
  if (owner_.ui_->editDepth++ == 0 && owner_.ui_->editHistory && owner_.ui_->roiPurpose &&
      owner_.ui_->matchingTabs && !owner_.ui_->restoringEdit)
    before_ = owner_.captureEditState();
}

EditGuard::~EditGuard() {
  --owner_.ui_->editDepth;
  if (!before_ || std::uncaught_exceptions()) return;
  auto after = owner_.captureEditState();
  if (before_->key != after->key)
    owner_.ui_->editHistory->push(
        new StudioEditCommand(owner_, std::move(before_), std::move(after), text_, merge_));
}

QString MainWindow::editMergeKey(const QString& field) const {
  return QString::number(ui_->editNavigation) + ':' + field + ':' +
         session_->images.value(session_->activeImage).id + ':' +
         (session_->nodeContext()
              ? session_->workflowIds.value(session_->selectedStep)
              : QStringLiteral("basic-%1").arg(int(session_->document.parameters.algorithm)));
}

std::shared_ptr<EditState> MainWindow::captureEditState() const {
  auto s = std::make_shared<EditState>();
  s->document = session_->document;
  s->inputKey = session_->activeInputKey;
  s->preferredInputs = session_->preferredInputs;
  s->images = session_->images;
  s->basicParameters =
      session_->nodeContext() ? session_->workbenchParameters : session_->document.parameters;
  if (session_->activeImage >= 0 && session_->activeImage < s->images.size()) {
    s->images[session_->activeImage].document = session_->document;
    s->images[session_->activeImage].document.parameters = s->basicParameters;
  }
  // Keep immutable image/model resources, never execution results or timings.
  for (auto& image : s->images) {
    image.result = {};
    image.workflowResult = {};
    image.batchState = SampleRunState::Idle;
    image.resultVersion = image.workflowResultVersion = 0;
  }
  s->workflow = session_->workflow;
  s->ids = session_->workflowIds;
  s->aliases = session_->workflowAliases;
  s->sharedRanges = session_->sharedRanges;
  s->basicRanges = session_->workbenchRanges;
  s->models = session_->models;
  s->inputs = session_->workflowInputs;
  s->links = session_->workflowLinks;
  s->positions = session_->workflowPositions;
  if (s->positions.size() != session_->workflow.size() + 1)
    s->positions = ui_->workflowView->nodePositions();
  s->active = session_->activeImage;
  s->selected = session_->selectedStep;
  s->output = session_->workflowOutput;
  s->debugId = session_->debugNodeId;
  s->workflowMode = session_->workflowMode;
  s->role = ui_->roiPurpose->currentIndex();
  s->matchingTab = ui_->matchingTabs->currentIndex();
  QDataStream out(&s->key, QIODevice::WriteOnly);
  out.setVersion(QDataStream::Qt_5_15);
  out << s->ids << s->aliases << s->inputs << s->links << s->positions << s->output
      << s->workflow.size();
  for (const auto& p : s->workflow)
    parameters(out, p);
  ranges(out, s->sharedRanges);
  ranges(out, s->basicRanges);
  out << s->images.size();
  for (const auto& image : s->images) {
    out << image.id;
    configuration(out, image.document);
  }
  if (s->images.isEmpty()) parameters(out, s->basicParameters);
  out << s->models.size();
  for (const auto& m : s->models)
    out << QJsonDocument(modelSettingsJson(m)).toJson(QJsonDocument::Compact)
        << m.preview.cacheKey();
  return s;
}

void MainWindow::restoreEditState(const EditState& s) {
  const auto currentState = captureEditState();
  // Compare execution configuration, not cached model training metadata or
  // canvas positions. Independent debugging must not invalidate the graph.
  const auto contextKey = [](const EditState& state, const ImageResource& image, bool workflow) {
    QByteArray key;
    QDataStream out(&key, QIODevice::WriteOnly);
    out.setVersion(QDataStream::Qt_5_15);
    const auto& doc = image.document;
    out << doc.imagePath << doc.pixelKey << doc.preview.cacheKey();
    if (workflow) {
      out << state.ids << state.aliases << state.inputs << state.links << state.output;
      for (const auto& p : state.workflow)
        parameters(out, p);
      ranges(out, state.sharedRanges);
      ranges(out, doc.nodeSettings);
      out << doc.rangeOverrides;
    } else {
      parameters(out, doc.parameters);
      ranges(out, state.basicRanges);
      ranges(out, doc.workbenchRanges);
      out << doc.workbenchOverrides;
    }
    for (const auto& model : state.models) {
      if (model.independent == workflow) continue;
      auto settings = modelSettingsJson(model);
      for (const char* derived : {"artifactKey", "originX", "originY", "buildMs", "generation"})
        settings.remove(derived);
      out << QJsonDocument(settings).toJson(QJsonDocument::Compact) << model.preview.cacheKey();
    }
    return key;
  };
  {
    const QScopedValueRollback<bool> guard(ui_->restoringEdit, true);
    stopExecution();
    ui_->pendingImage.clear();
    ++session_->revision;
    ++ui_->editNavigation;
    if (session_->workflowMode != s.workflowMode) setWorkflowMode(s.workflowMode);
    auto restoredImages = s.images;
    for (auto& image : restoredImages) {
      image.version = image.baseVersion = session_->revision;
      for (int i = 0; i < session_->images.size(); ++i) {
        const auto& current = session_->images[i];
        if (current.id != image.id) continue;
        image.checked = current.checked;
        if (contextKey(s, image, true) ==
            contextKey(*currentState, currentState->images[i], true)) {
          image.workflowResult = current.workflowResult;
          image.version = current.version;
          image.workflowResultVersion = current.workflowResultVersion;
        }
        if (contextKey(s, image, false) ==
            contextKey(*currentState, currentState->images[i], false)) {
          image.result = current.result;
          image.baseVersion = current.baseVersion;
          image.resultVersion = current.resultVersion;
        }
      }
    }
    session_->images = std::move(restoredImages);
    session_->activeImage = s.active;
    session_->workflow = s.workflow;
    session_->workflowIds = s.ids;
    session_->workflowAliases = s.aliases;
    session_->workflowInputs = s.inputs;
    session_->workflowLinks = s.links;
    session_->workflowPositions = s.positions;
    session_->workflowOutput = s.output;
    session_->sharedRanges = s.sharedRanges;
    session_->workbenchRanges = s.basicRanges;
    session_->models = s.models;
    session_->workbenchParameters = s.basicParameters;
    session_->debugNodeId = s.debugId;
    session_->activeInputKey = s.inputKey;
    session_->preferredInputs = s.preferredInputs;
    session_->selectedStep = s.selected;
    session_->document = s.document;
    session_->result = {};
    if (session_->activeImage >= 0 && session_->activeImage < session_->images.size()) {
      const auto& image = session_->images[session_->activeImage];
      if (session_->nodeContext() && image.workflowResultVersion == image.version)
        session_->result = image.workflowResult;
      else if (!session_->nodeContext() && image.resultVersion == image.baseVersion)
        session_->result = image.result;
    }
    ui_->lastSingleImage.clear();
    {
      const QSignalBlocker block(ui_->matchingTabs);
      ui_->matchingTabs->setCurrentIndex(s.matchingTab);
    }
    ui_->view->setImage(session_->document.preview, true);
    syncParameters();
    syncNodeSettings();
    ui_->roiPurpose->setCurrentIndex(std::min(s.role, ui_->roiPurpose->count() - 1));
    showResult(session_->result);
    ui_->workflowView->resetExecution();
    refreshWorkflow();
    refreshContext();
    updateRangeView();
    refreshFilm();
    refreshExecutionTiming(true);
    setOperatorStatus(QStringLiteral("待运行"), "empty");
  }
  updateActions();
  schedulePreview();
}

void MainWindow::resetEditHistory() {
  ui_->pinnedViewNode.clear();
  if (ui_->pinView && session_->nodeContext())
    refreshNodeOutput();
  else if (ui_->pinView)
    refreshViewIdentity();
  if (ui_->editHistory) ui_->editHistory->clear();
  ++ui_->editNavigation;
}
}  // namespace workbench
