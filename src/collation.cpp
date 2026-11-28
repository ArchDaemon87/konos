#include "collation.h"

#include <QCollator>
#include <QString>

QCollator &textCollator()
{
    static QCollator c = [] {
        QCollator x;
        x.setNumericMode(true);
        x.setCaseSensitivity(Qt::CaseInsensitive);
        return x;
    }();
    return c;
}

bool textBefore(const QString &a, const QString &b) { return textCollator().compare(a, b) < 0; }
