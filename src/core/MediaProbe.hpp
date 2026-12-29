#pragma once

#include <QString>
#include <QtGlobal>

#include <obs.h>

namespace obs_inputswitcher::media {

enum class FileMediaKind {
    Video = 0,
    Audio = 1,
    Image = 2,
};

FileMediaKind classifyFileMediaKind(const QString &filePath);
qint64 probeFileDurationMs(const QString &filePath);
bool cueFirstVideoFrame(obs_source_t *asyncVideoSource, const QString &filePath);

} // namespace obs_inputswitcher::media
