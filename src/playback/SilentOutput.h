#pragma once

#include <QByteArray>

inline bool measurementNullOutput()
{
    return qgetenv("MUZAITEN_AUDIO_SINK") == "fakesink";
}

inline bool clockedNullOutput()
{
    return measurementNullOutput() || qEnvironmentVariableIsSet("MUZAITEN_DEMO_SILENT_AUDIO");
}
