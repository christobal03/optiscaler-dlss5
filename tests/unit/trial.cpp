// A start that may take the game down (misc/StartTrial.h).
#include "check.h"
#include <misc/StartTrial.h>

int main()
{
    const auto folder = std::filesystem::temp_directory_path() / "opti-trial";
    std::filesystem::remove_all(folder);
    std::filesystem::create_directories(folder);
    const auto start = [&] { StartTrial t(L"trial.txt"); t.Folder(folder); return t; };

    { auto t = start(); CHECK(!t.FailedBefore()); t.Begin(); }                          // it crashed
    { auto t = start(); CHECK(t.FailedBefore()); CHECK(!t.FailedBefore()); }            // said once, and not begun again
    { auto t = start(); CHECK(!t.FailedBefore()); t.Begin(); t.End(); }                 // left in order
    { auto t = start(); CHECK(!t.FailedBefore()); t.Begin(); for (int i = 0; i < StartTrial::kEnough; ++i) t.Worked(); t.Begin(); } // worked, crashed later
    { auto t = start(); CHECK(!t.FailedBefore()); t.Begin(); for (int i = 0; i < 20; ++i) t.Worked(); }                             // too soon to say
    { auto t = start(); CHECK(t.FailedBefore()); }
    { StartTrial t(L"trial.txt"); CHECK(!t.FailedBefore()); t.Begin(); t.Worked(); t.End(); } // no folder: nothing is written
    std::filesystem::remove_all(folder);
    return Over("trial");
}
