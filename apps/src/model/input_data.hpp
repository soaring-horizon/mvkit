// Copyright 2026 MVKit contributors
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <atomic>

#include "model/document.hpp"

namespace workbench {

mv::MvImage readInputImage(const QString& path);
SourceData loadMultiViewData(const QStringList& paths, const QStringList& views,
                             const std::atomic_bool* cancelled = nullptr);
SourceData loadSourceData(const QStringList& paths, bool sequence,
                          const std::atomic_bool* cancelled = nullptr);
SourceData resolveSourceData(const Document& document, const QString& binding);
QJsonObject sourceInputsJson(const Document& document, const QString& project);
void readSourceInputs(Document& document, const QJsonObject& json, const QString& project,
                      const std::atomic_bool* cancelled = nullptr);

}  // namespace workbench
