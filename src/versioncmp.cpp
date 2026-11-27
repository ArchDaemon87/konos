#include "versioncmp.h"

#include <QList>
#include <QRegularExpression>

int compareVersions(const QString &a, const QString &b)
{
    static const QRegularExpression re(R"(^v?(\d+(?:\.\d+)*)(?:-?([a-z]+)\.?(\d*))?)",
                                       QRegularExpression::CaseInsensitiveOption);
    auto parse = [](const QString &s, QList<int> &nums, int &rank, int &n) {
        const auto m = re.match(s.trimmed());
        for (const QString &p : m.captured(1).split('.', Qt::SkipEmptyParts))
            nums << p.toInt();
        while (nums.size() < 3)
            nums << 0;
        // A release without a channel comes after its betas and release candidates.
        const QString ch = m.captured(2).toLower();
        rank = ch.isEmpty() ? 4 : ch == "rc" ? 3 : ch == "beta" ? 2 : ch == "alpha" ? 1 : 0;
        n = m.captured(3).toInt();
    };
    QList<int> na, nb;
    int ra, rb, xa, xb;
    parse(a, na, ra, xa);
    parse(b, nb, rb, xb);
    for (int i = 0; i < qMax(na.size(), nb.size()); ++i) {
        const int x = na.value(i), y = nb.value(i);
        if (x != y)
            return x < y ? -1 : 1;
    }
    if (ra != rb)
        return ra < rb ? -1 : 1;
    return xa == xb ? 0 : xa < xb ? -1 : 1;
}
