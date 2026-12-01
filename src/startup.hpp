#pragma once

#include <functional>

#include <qobject.h>

namespace qs::windows::startup {

void afterFirstFrame(QObject* context, std::function<void()> callback);
[[nodiscard]] bool awaitingFirstFrame();
void armFallback();
void noteFirstFrame();
void setSettledListener(std::function<void()> listener);
[[nodiscard]] bool settled();

} // namespace qs::windows::startup
