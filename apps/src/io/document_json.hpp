// Copyright 2026 MVKit contributors
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <atomic>

#include "model/document.hpp"

namespace workbench {

QJsonObject nodeSettingsJson(const NodeSettings& settings);
NodeSettings nodeSettingsFromJson(const QJsonObject& object);
QJsonObject parametersJson(const Parameters& parameters, const QString& path);
Parameters parametersFromJson(const QJsonObject& values, const QString& path, bool draft = false);
QJsonObject projectJson(const Document& document, const QString& projectPath, bool draft = false);
void saveProject(const Document& document, const QString& path);
Document loadProject(const QString& path);
Document documentFromJson(const QJsonObject& root, const QString& projectPath, bool draft = false,
                          const std::atomic_bool* cancelled = nullptr);

}  // namespace workbench
