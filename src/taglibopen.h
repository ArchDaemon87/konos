#pragma once

#include <QByteArray>
#include <QFile>
#include <QFileInfo>
#include <QString>

#include <taglib/aifffile.h>
#include <taglib/apefile.h>
#include <taglib/asffile.h>
#include <taglib/audioproperties.h>
#include <taglib/dsffile.h>
#include <taglib/fileref.h>
#include <taglib/flacfile.h>
#include <taglib/mp4file.h>
#include <taglib/mpcfile.h>
#include <taglib/mpegfile.h>
#include <taglib/opusfile.h>
#include <taglib/trueaudiofile.h>
#include <taglib/vorbisfile.h>
#include <taglib/wavfile.h>
#include <taglib/wavpackfile.h>

// Constructs a TagLib::FileRef directly by file suffix instead of calling
// TagLib::FileRef(path), which iterates TagLib's global FileTypeResolver list.
// libVLC's libtaglib_plugin.so registers a FileTypeResolver on load and does
// not unregister it cleanly before dlclose(), causing a SIGSEGV in
// Thread-safe helper for TagLib::FileRef::parse() across worker threads.
inline TagLib::FileRef openTagLibFile(const QString &path, bool readAudioProperties = true)
{
    const QByteArray encoded = QFile::encodeName(path);
    const char *p = encoded.constData();
    const auto style = TagLib::AudioProperties::Fast;
    const QString ext = QFileInfo(path).suffix().toLower();

    TagLib::File *file = nullptr;
    if (ext == QLatin1String("mp3"))
        file = new TagLib::MPEG::File(p, readAudioProperties, style);
    else if (ext == QLatin1String("flac"))
        file = new TagLib::FLAC::File(p, readAudioProperties, style);
    else if (ext == QLatin1String("ogg") || ext == QLatin1String("oga"))
        file = new TagLib::Ogg::Vorbis::File(p, readAudioProperties, style);
    else if (ext == QLatin1String("opus"))
        file = new TagLib::Ogg::Opus::File(p, readAudioProperties, style);
    else if (ext == QLatin1String("m4a") || ext == QLatin1String("m4b") || ext == QLatin1String("m4p") ||
             ext == QLatin1String("mp4") || ext == QLatin1String("aac"))
        file = new TagLib::MP4::File(p, readAudioProperties, style);
    else if (ext == QLatin1String("wav"))
        file = new TagLib::RIFF::WAV::File(p, readAudioProperties, style);
    else if (ext == QLatin1String("aif") || ext == QLatin1String("aiff"))
        file = new TagLib::RIFF::AIFF::File(p, readAudioProperties, style);
    else if (ext == QLatin1String("wma") || ext == QLatin1String("asf"))
        file = new TagLib::ASF::File(p, readAudioProperties, style);
    else if (ext == QLatin1String("ape"))
        file = new TagLib::APE::File(p, readAudioProperties, style);
    else if (ext == QLatin1String("wv"))
        file = new TagLib::WavPack::File(p, readAudioProperties, style);
    else if (ext == QLatin1String("mpc"))
        file = new TagLib::MPC::File(p, readAudioProperties, style);
    else if (ext == QLatin1String("tta"))
        file = new TagLib::TrueAudio::File(p, readAudioProperties, style);
    else if (ext == QLatin1String("dsf"))
        file = new TagLib::DSF::File(p, readAudioProperties, style);

    if (file && !file->isValid()) {
        delete file;
        file = nullptr;
    }
    return TagLib::FileRef(file);
}
