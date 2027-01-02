// Four places to save at for each game (dlssnr/DlssNr_Profiles.h).
#include "check.h"
#include <dlssnr/DlssNr_Profiles.h>

using namespace DlssNrProfiles;

int main()
{
    const auto folder = std::filesystem::temp_directory_path() / "profiles-test" / "deeper";
    std::filesystem::remove_all(folder.parent_path());
    Store s;
    CHECK(!s.Save(0, { {}, { { "Passes", "2" } } }, true)); // not opened
    s.Open(folder);

    for (int i = 0; i < kSlots; ++i)
        CHECK(!s.At(i).Used());

    CHECK(s.UndoSlot() == -1 && !s.Undo() && !s.Empty(0));
    const Profile a { { { "passes", "2" }, { "date", "2027-01-02 00:05" } }, { { "Passes", "2" }, { "PassStyles", "1,2" }, { "Empty", "" }, { "Odd", "a=b" } } };
    const Profile b { { { "passes", "3" } }, { { "Passes", "3" }, { "PassStyles", "auto" } } };
    CHECK(s.Save(0, a, true) && s.Save(3, b, false) && !s.Save(4, b, true) && !s.Save(-1, b, true));
    {
        // As the next start finds them.
        Store next;
        next.Open(folder);
        CHECK(next.At(0).values == a.values && next.At(0).said == a.said && next.At(3).values == b.values && !next.At(1).Used());
        CHECK(next.At(0).Said("date") == "2027-01-02 00:05" && next.At(0).Said("no").empty());
    }

    // Written over, and had back: once.
    CHECK(s.Save(0, b, true) && s.At(0).values == b.values && s.UndoSlot() == 0 && s.Undo() && s.At(0).values == a.values && !s.Undo());
    // The one in use, kept by itself: that is no step to take back.
    CHECK(s.Save(3, a, false) && s.UndoSlot() == -1);
    // Emptied, and had back.
    CHECK(s.Empty(3) && !s.At(3).Used() && !std::filesystem::exists(folder / "profile4.txt") && s.Undo() && s.At(3).values == a.values && std::filesystem::exists(folder / "profile4.txt"));
    // A new one, taken back: gone.
    CHECK(s.Save(1, a, true) && s.UndoEmpties() && s.Undo() && !s.At(1).Used() && !std::filesystem::exists(folder / "profile2.txt"));

    // Cut off while it was written: none, and not half of one.
    std::ofstream(folder / "profile3.txt") << "[said]\npasses=2\n[settings]\nPasses=2\n";
    Store cut;
    cut.Open(folder);
    CHECK(!cut.At(2).Used() && cut.At(0).Used());

    CHECK(Alike(a.values, a.values) && !Alike(a.values, b.values));
    Values more = a.values;
    more.emplace_back("New", "1");
    CHECK(Alike(a.values, more) && Alike(more, a.values)); // from before there was such a setting
    std::filesystem::remove_all(folder.parent_path());
    return Over("profiles");
}
