#pragma once

#include <functional>

#include <qbytearray.h>
#include <qhash.h>
#include <qstring.h>

namespace qs::windows::blackbox {

// Records the window manager's own debug lines all the time, so that a fault nobody can repeat can still be
// read afterwards. Everything stays on this computer, under Riceport\logs\caja, a few files of limited size.
// What logs single keys is never recorded.
void start();

// Whatever could not be written yet, for a process about to die. Never waits.
void flushNow();

// Files the user's "I just saw a fault": the last minute of the record and the state of every window,
// in a folder of its own under Riceport\logs\fallos. Returns the folder, empty when it could not be made.
QString fileFault(const QString& note);

// More files for each fault: name and contents, asked for on the main thread.
void describeWith(std::function<QHash<QString, QByteArray>()> describe);

} // namespace qs::windows::blackbox
