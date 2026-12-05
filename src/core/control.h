// Starting, pausing and stopping the game, for the shell's Game menu.
#pragma once
#include <string>
#include <vector>

namespace core {

enum class State { NoGame, Ready, Running, Paused };

State state();
inline bool isGameImported() { return state() != State::NoGame; }
inline bool isRunning() { return state() == State::Running || state() == State::Paused; }
// Looks at userdata/game again, after an import.
void refresh();

bool start(std::string& error);
void stop();
void setPaused(bool paused);
// While on, the game runs as fast as the PC can (for cutscenes), showing every fourth picture.
void setFastForward(bool on);
// 60 even frames a second: corrects the game's frame limiter (the game measures its own time, so it keeps its speed).
void setFps60(bool on);

std::vector<std::string> bootReport();

// Asks Windows not to slow the program down while its window is in the background or hidden: power throttling
// (EcoQoS) would move its threads to the efficiency cores, and the game must keep real time there as well.
void keepFullSpeed();

// The newest pictures of the two screens (top-down RGBA), when there are new ones since `seen`.
bool takeScreens(unsigned long long& seen, std::vector<unsigned>* rgba, int* width, int* height);
// True once the game has stopped by itself (crash, fatal error, exit); reason says why.
bool ended(std::string& reason);

}  // namespace core
