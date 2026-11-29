#pragma once

namespace linux_crash {

void BlockQuit();
void Install();
void StartWatchdog();
const char* BuildId();
void SetStallSecondsForTest(int seconds);

}  // namespace linux_crash
