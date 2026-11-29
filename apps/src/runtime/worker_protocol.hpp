// Copyright 2026 MVKit contributors
// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "runtime/execution.hpp"

namespace workbench {
inline constexpr qint64 workerPacketByteLimit = 1024LL * 1024 * 1024;
void writeWorkerRequest(const QString& path, const Document& document,
                        qint64 maxBytes = workerPacketByteLimit);
Document readWorkerRequest(const QString& path);
void writeWorkerResult(const QString& path, const Result& result,
                       qint64 maxBytes = workerPacketByteLimit);
Result readWorkerResult(const QString& path, const Document& input);
QByteArray encodeImage(const mv::MvImage& image);
mv::MvImage decodeImage(const QByteArray& bytes);
}  // namespace workbench
