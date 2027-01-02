#pragma once

// Four sets of settings of DLSS 5 for each game, as the places to save at in a game: one small text file each, in a folder beside the ini.
// The one that is in use is always what the ini says; what is written over or emptied can be had back once, until the game is closed.
// Knows nothing of the menu nor of what the settings are.

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace DlssNrProfiles
{
constexpr int kSlots = 4;
using Values = std::vector<std::pair<std::string, std::string>>;

struct Profile
{
    Values said;   // what the list shows of it
    Values values; // the settings

    bool Used() const { return !values.empty(); }

    static const std::string* Find(const Values& in, const std::string& key)
    {
        for (const auto& [k, v] : in)
            if (k == key)
                return &v;

        return nullptr;
    }

    std::string Said(const std::string& key) const
    {
        const auto* v = Find(said, key);
        return v != nullptr ? *v : std::string();
    }
};

// Of what both of them have: one from an older version lacks what came after it, and that is no difference.
inline bool Alike(const Values& a, const Values& b)
{
    return std::all_of(a.begin(), a.end(), [&](const auto& x)
                       {
                           const auto* other = Profile::Find(b, x.first);
                           return other == nullptr || *other == x.second;
                       });
}

inline Profile Read(const std::filesystem::path& path)
{
    Profile p;
    std::ifstream in(path);
    std::string line;
    Values* to = nullptr;

    while (std::getline(in, line))
    {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();

        if (line == "[said]")
            to = &p.said;
        else if (line == "[settings]")
            to = &p.values;
        else if (const auto at = line.find('='); to != nullptr && at != std::string::npos && at > 0)
            to->emplace_back(line.substr(0, at), line.substr(at + 1));
    }

    // Cut off in the middle: then it is none.
    if (Profile::Find(p.values, "end") == nullptr)
        return {};

    p.values.pop_back();
    return p;
}

// Whole or not at all: beside it first.
inline bool Write(const std::filesystem::path& path, const Profile& p)
{
    std::error_code error;
    std::filesystem::create_directories(path.parent_path(), error);
    auto beside = path;
    beside += ".new";
    {
        std::ofstream out(beside, std::ios::trunc | std::ios::binary);
        out << "[said]\n";

        for (const auto& [k, v] : p.said)
            out << k << "=" << v << "\n";

        out << "[settings]\n";

        for (const auto& [k, v] : p.values)
            out << k << "=" << v << "\n";

        out << "end=1\n";
        out.flush();

        if (!out.good())
            return false;
    }
    std::filesystem::rename(beside, path, error);

    if (error)
        std::filesystem::remove(beside, error), error = std::make_error_code(std::errc::io_error);

    return !error;
}

class Store
{
  public:
    void Open(const std::filesystem::path& folder)
    {
        _folder = folder;
        _undo.reset();

        for (int i = 0; i < kSlots; ++i)
            _slots[i] = Read(Path(i));
    }

    bool Opened() const { return !_folder.empty(); }
    const Profile& At(int slot) const { return _slots[std::clamp(slot, 0, kSlots - 1)]; }

    // undo: it was asked for by hand, and can be taken back.
    bool Save(int slot, const Profile& p, bool undo)
    {
        if (!Good(slot) || !Write(Path(slot), p))
            return false;

        if (undo)
            _undo = { slot, _slots[slot] };

        _slots[slot] = p;
        return true;
    }

    bool Empty(int slot)
    {
        std::error_code error;

        if (!Good(slot) || !_slots[slot].Used() || !std::filesystem::remove(Path(slot), error) || error)
            return false;

        _undo = { slot, _slots[slot] };
        _slots[slot] = {};
        return true;
    }

    // The one that can be had back; -1: none.
    int UndoSlot() const { return _undo.has_value() ? _undo->first : -1; }

    // There was nothing in it: then that is what it goes back to.
    bool UndoEmpties() const { return _undo.has_value() && !_undo->second.Used(); }

    bool Undo()
    {
        if (!_undo.has_value())
            return false;

        const auto [slot, was] = *_undo;
        std::error_code error;

        if (was.Used() ? !Write(Path(slot), was) : (std::filesystem::remove(Path(slot), error), (bool) error))
            return false;

        _slots[slot] = was;
        _undo.reset();
        return true;
    }

  private:
    bool Good(int slot) const { return Opened() && slot >= 0 && slot < kSlots; }
    std::filesystem::path Path(int slot) const { return _folder / ("profile" + std::to_string(slot + 1) + ".txt"); }

    std::filesystem::path _folder;
    Profile _slots[kSlots];
    std::optional<std::pair<int, Profile>> _undo;
};
} // namespace DlssNrProfiles
