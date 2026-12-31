#pragma once

#include <filesystem>
#include <fstream>
#include <string>

// Something that may take the whole game down when it begins: noted in a file before it does, and crossed out once it has worked for a
// while or the game was left in order. A note that is still there at the next start says that it was the last thing the game did.
class StartTrial
{
  public:
    explicit StartTrial(const wchar_t* name) : _name(name) {}

    void Folder(const std::filesystem::path& folder) { _file = folder / _name; }

    // Of the last time. Asked once: the note is taken away with it.
    bool FailedBefore()
    {
        std::error_code e;
        return !_file.empty() && std::filesystem::remove(_file, e);
    }

    void Begin()
    {
        if (_done || _on || _file.empty())
            return;

        _on = (bool) (std::ofstream(_file) << "Written when it began, taken away once it had worked. Can be deleted.\n");
    }

    // One time that it worked: enough of them, and it is trusted for as long as the game runs.
    void Worked()
    {
        if (_on && ++_worked >= kEnough)
            End(), _done = true;
    }

    // The game is left, or what was tried is.
    void End()
    {
        if (!_on)
            return;

        std::error_code e;
        std::filesystem::remove(_file, e);
        _on = false;
    }

    static constexpr int kEnough = 600;

  private:
    std::wstring _name;
    std::filesystem::path _file;
    bool _on = false, _done = false;
    int _worked = 0;
};
