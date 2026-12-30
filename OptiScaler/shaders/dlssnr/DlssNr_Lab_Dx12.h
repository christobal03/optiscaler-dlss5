#pragma once

// DLSS 5 Lab: keeps the pictures of every size the model was tried at (DlssNr_LabLook.h says how far apart they are), writes them to a
// folder, and puts them on the screen, whole, one in the place of the other.
//
// Nothing goes on the list but copies: the game's state is left as it is. The pictures are in the computer's memory.
#include <d3d12.h>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <memory>
#include <mutex>
#include <vector>

#include <dlssnr/DlssNr_LabLook.h>

class DlssNrLab_Dx12
{
  public:
    static constexpr unsigned int kSeries = 6; // of the moment that is played again, the last ones
    static constexpr unsigned int kFilm = 9;   // films: the last nine frames of it for every step, as the highest Speed has them

    // The first one is without DLSS 5, the second one everything whole. False: no memory, or a picture that cannot be read.
    bool Begin(ID3D12Resource* target, const std::vector<DlssNrLab::Step>& sizes, const DlssNrLab::Run& about, const std::filesystem::path& folder, bool films = false);
    // Without a folder they are only kept to be shown. Others from here on, no more than Begin was given: those before stay the same.
    void Steps(const std::vector<DlssNrLab::Step>& sizes);
    // The pictures of this one are taken from the next moment played.
    void Want(int step);
    bool Busy() const { return _want >= 0 || _wait > 0 || (_shared != nullptr && _shared->working); }
    bool Wanting() const { return _want >= 0; }
    bool Failed() const { return _failed; }
    bool Unreadable() const { return _unreadable; } // and not that there is no room
    void Cost(int step, double ms, double memory);
    // All of it, to results.txt.
    void End(bool complete);
    void LetGo();

    // at: which frame of the moment is on, of; -1 none. before: as the game drew it.
    void Take(ID3D12GraphicsCommandList* list, ID3D12Resource* target, D3D12_RESOURCE_STATES state, int at, int of, bool before);
    // Every frame, after everything else.
    void Tick(ID3D12GraphicsCommandList* list, ID3D12Resource* target, D3D12_RESOURCE_STATES state);

    // From the menu's thread.
    void Show(int step) { _show = step; }
    void ShowFilm(int step, int frame) { _show = step < 0 ? -1 : step * (int) kFilm + std::clamp(frame, 0, (int) kFilm - 1); }
    int Shown() const { return _show; }
    std::vector<DlssNrLab::Step> Pictures() const; // the ones there is a picture of
    int Step(size_t picture) const;    // of Pictures
    static void LeaveOut(const std::string& folder, bool out); // of the averages
    static std::vector<DlssNrLab::Run> Runs(); // every one there is a results.txt of, the newest first

  private:
    struct Shared
    {
        std::atomic<bool> working = false;
        std::mutex mutex;
        DlssNrLab::Run run;
        std::vector<char> there;
        DlssNrLab::Frame whole, bare; // bare: as the game drew it
        DlssNrLab::Added added;       // by the whole one
        std::vector<std::vector<float>> game; // light, every second pixel
        float floor = 0.0f, exposure = 1.0f;
    };

    struct Buffer
    {
        ID3D12Resource* r = nullptr;
        bool readable = false;
    };

    void Look(int step);
    void Copy(ID3D12GraphicsCommandList* list, ID3D12Resource* target, D3D12_RESOURCE_STATES state, Buffer& b, bool back);

    std::shared_ptr<Shared> _shared;
    std::vector<DlssNrLab::Step> _sizes;
    std::vector<Buffer> _pictures;
    Buffer _series[kSeries - 1];
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT _layout {};
    D3D12_RESOURCE_DESC _desc {};
    std::filesystem::path _folder;
    int _want = -1, _wait = 0, _looked = -1;
    unsigned int _taken = 0;
    unsigned int _each = 1; // pictures of a step
    bool _failed = false, _unreadable = false;
    std::atomic<int> _show = -1;
    std::vector<std::pair<ID3D12Resource*, int>> _old;
};
