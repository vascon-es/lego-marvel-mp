#pragma once

#include <string>
#include <vector>

// F1 menu (room, code, P2P, players, chat) and names above the other players' characters.
// Draws in the game's Direct3D 9 Present; the camera matrix comes from the game's own shader constants.
namespace runtime::overlay {

struct Tag {
    std::string name;
    float x = 0, y = 0, z = 0; // world position (already at head height)
};

using LogFn = void (*)(const std::string&);
using ApplyFn = void (*)(const std::string& room, const std::string& name, const std::string& password);

bool Install(std::string* error);
void SetLog(LogFn fn);
void Shutdown();      // DLL unloading (game closing): gives the window back and ignores calls
bool ShuttingDown();
unsigned RenderedFrames(); // frames drawn so far (counted in the Direct3D hook)
void Stage(const char* stage);   // marks the stage (shows up in the log if the game aborts)
const char* LastStage();
bool Installed();
void SetApplyCallback(ApplyFn fn); // change room/nick/password (called on the game thread)
void SetProbe(float x, float y, float z); // P1 position: used to find the camera matrix
void SetTags(std::vector<Tag> tags);
void GameTick(); // on the game thread: applies menu requests
bool MenuOpen();
std::string DebugText();

} // namespace runtime::overlay
