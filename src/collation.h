#pragma once

class QCollator;
class QString;

// The collation the whole app sorts text with: numbers in numeric order
// ("Part 2" before "Part 10") and case ignored. One instance, because a
// QCollator is not cheap to build and every view must agree on the order.
QCollator &textCollator();

// Whether a sorts before b in that collation.
bool textBefore(const QString &a, const QString &b);
