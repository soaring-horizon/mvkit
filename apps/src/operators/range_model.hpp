// Copyright 2026 MVKit contributors
// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <QJsonArray>

#include "runtime/execution.hpp"

namespace workbench {
QJsonObject modelSettingsJson(const ModelResource& model);
ModelResource modelSettingsFromJson(const QJsonObject& object);
QString modelBuildKey(const ModelResource& model);
const ModelResource* findModel(const QVector<ModelResource>& models, const QString& id);
QString referenceImageKey(const mv::MvImage& image);
mv::MvRegion trainingDomain(const ModelResource& model);
void buildModel(ModelResource& model);
mv::MvHandle deserializeModelArtifact(const QByteArray& artifact);
Result findWithModel(const Document& input, ModelResource& model);
mv::MvRegion resolveRange(const Document& root, int node, const NodeSettings& settings,
                          const mv::MvImage& image, const QVector<NodeOutput>& outputs);
QJsonArray saveModels(const QVector<ModelResource>& models, const QString& projectPath);
QVector<ModelResource> loadModels(const QJsonArray& array, const QString& projectPath,
                                  const std::atomic_bool* cancelled = nullptr);
ModelResource loadTemplateFile(const QString& path, Algorithm expected);
void saveTemplateFile(const ModelResource& model, const QString& path, bool nativeModel = false);
}  // namespace workbench
