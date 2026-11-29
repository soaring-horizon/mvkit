// Copyright 2026 MVKit contributors
// SPDX-License-Identifier: Apache-2.0
#include <QCoreApplication>
#include <QDir>
#include <cstdio>
#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#endif

#include "runtime/worker_protocol.hpp"

namespace {
void reportNode(int node) {
  const auto record = QByteArray("node:") + QByteArray::number(node) + '\n';
#ifdef Q_OS_WIN
  const auto pipe = GetStdHandle(STD_OUTPUT_HANDLE);
  if (pipe && pipe != INVALID_HANDLE_VALUE) {
    DWORD written = 0;
    WriteFile(pipe, record.constData(), DWORD(record.size()), &written, nullptr);
  }
#else
  std::fwrite(record.constData(), 1, std::size_t(record.size()), stdout);
  std::fflush(stdout);
#endif
}

int reportFailure(const QDir& directory, const QString& error) {
  try {
    workbench::Result result;
    result.error = error;
    workbench::writeWorkerResult(directory.filePath("result.bin"), result);
  } catch (...) {
    const auto message = error.toUtf8().left(4000);
    std::fprintf(stderr, "Cannot write worker error result: %s\n", message.constData());
    std::fflush(stderr);
  }
  return 1;
}
}  // namespace

int main(int argc, char** argv) {
  QCoreApplication app(argc, argv);
  if (app.arguments().size() != 2 && app.arguments().size() != 3) return 2;
  const QDir directory(app.arguments()[1]);
  try {
    auto document = workbench::readWorkerRequest(directory.filePath("request.bin"));
    if (app.arguments().size() == 3) document.batchCalibrationDirectory = app.arguments().at(2);
    workbench::writeWorkerResult(directory.filePath("result.bin"),
                                 workbench::execute(document, reportNode));
    return 0;
  } catch (const std::exception& error) {
    return reportFailure(directory, QString::fromUtf8(error.what()));
  } catch (...) {
    return reportFailure(directory, QStringLiteral("计算进程遇到未知异常"));
  }
}
