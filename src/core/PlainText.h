#pragma once
#include <QString>

namespace PlainText {
// Editor plain text uses spaces for no-break spaces and LF for paragraph separators.
QString normalize(QString text);
}
