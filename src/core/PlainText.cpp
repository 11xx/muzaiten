#include "core/PlainText.h"

QString PlainText::normalize(QString text)
{
    for (QChar &character : text) {
        if (character == QChar(0x00a0)) character = QLatin1Char(' ');
        else if (character == QChar(0x2028) || character == QChar(0x2029)) character = QLatin1Char('\n');
    }
    return text;
}
