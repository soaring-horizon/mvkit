// Copyright 2026 MVKit contributors
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <atomic>

#include "model/document.hpp"

namespace workbench {

struct Result;
struct NodeOutput;

mv::MvStructuredLightModel readStructuredModel(const QByteArray& bytes);
QJsonObject structuredModelInfo(const QByteArray& bytes);
void validateStructuredCapture(const Document& document);
Document loadStructuredSequence(const QStringList& paths, const QString& model,
                                const std::atomic_bool* cancelled = nullptr);
QString generateStructuredPatterns(const QJsonObject& config, const QString& parent);
Result executeStructured(const Document& document, const NodeOutput* input = nullptr);
QString structuredImageKey(const Parameters& parameters);
QString structuredReasonText(int mask);

}  // namespace workbench
