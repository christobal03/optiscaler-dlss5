#include "pch.h"

#include "DlssNr_Lab_Dx12.h"
#include "DlssNr_Shot_Dx12.h"

#include <Util.h>

#include <algorithm>
#include <format>
#include <fstream>
#include <sstream>
#include <thread>

static constexpr int kLabBehind = 10; // frames after which the GPU is certainly done: there is no fence here

static void LabBarrier(ID3D12GraphicsCommandList* list, ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
{
    if (from == to)
        return;

    D3D12_RESOURCE_BARRIER b {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = { r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to };
    list->ResourceBarrier(1, &b);
}

// In the computer's memory, for the GPU and for us.
static bool LabMake(ID3D12Device* device, UINT64 bytes, ID3D12Resource** r)
{
    D3D12_HEAP_PROPERTIES heap {};
    heap.Type = D3D12_HEAP_TYPE_CUSTOM;
    heap.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK;
    heap.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
    D3D12_RESOURCE_DESC desc {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = 1, desc.DepthOrArraySize = 1, desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(r)));
}

void DlssNrLab_Dx12::LetGo()
{
    _show = -1;
    _want = -1, _wait = 0, _looked = -1;

    for (Buffer& b : _pictures)
        if (b.r != nullptr)
            _old.emplace_back(b.r, kLabBehind * 60);

    for (Buffer& b : _series)
    {
        if (b.r != nullptr)
            _old.emplace_back(b.r, kLabBehind * 60);

        b = {};
    }

    for (Buffer& b : _larger)
    {
        if (b.r != nullptr)
            _old.emplace_back(b.r, kLabBehind * 60);

        b = {};
    }

    _largerOf[0] = -1;

    // The thread that still looks at them has its own hold of the rest.
    if (_shared != nullptr)
    {
        std::lock_guard<std::mutex> lock(_shared->mutex);
        _shared->there.assign(_shared->there.size(), 0);
    }

    _pictures.clear();
}

bool DlssNrLab_Dx12::Begin(ID3D12Resource* target, const std::vector<DlssNrLab::Step>& sizes, const DlssNrLab::Run& about, const std::filesystem::path& folder)
{
    LetGo();
    _failed = true;
    _unreadable = false;

    if (target == nullptr || sizes.empty())
        return false;

    _desc = target->GetDesc();

    if (_desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || _desc.SampleDesc.Count != 1 || !DlssNrShot::Readable(_desc.Format))
    {
        LOG_WARN("DLSS 5 Lab: this game's pictures cannot be read, format {}", (int) _desc.Format);
        _unreadable = true;
        return false;
    }

    ID3D12Device* device = nullptr;

    if (FAILED(target->GetDevice(IID_PPV_ARGS(&device))) || device == nullptr)
        return false;

    UINT64 bytes = 0;
    device->GetCopyableFootprints(&_desc, 0, 1, 0, &_layout, nullptr, &_rowBytes, &bytes);
    MEMORYSTATUSEX memory { sizeof(memory) };
    const unsigned long long all = bytes * (sizes.size() + kSeries - 1);
    bool good = bytes > 0 && bytes != UINT64_MAX && GlobalMemoryStatusEx(&memory) && memory.ullAvailPhys > all + 2'000'000'000ull;

    if (!good)
        LOG_WARN("DLSS 5 Lab: {:.1f} GB are needed, {:.1f} are free", (double) all / 1e9, (double) memory.ullAvailPhys / 1e9);

    auto make = [&](Buffer& b)
    {
        b = {};
        good = good && LabMake(device, bytes, &b.r);
    };
    _pictures.resize(sizes.size());

    for (Buffer& b : _pictures)
        make(b);

    for (Buffer& b : _series)
        make(b);

    device->Release();

    if (!good)
    {
        LetGo();
        return false;
    }

    _sizes = sizes;
    _folder = folder;
    _shared = std::make_shared<Shared>();
    _shared->run = about;
    _shared->run.width = (int) _desc.Width, _shared->run.height = (int) _desc.Height;
    _shared->there.assign(sizes.size(), 0);
    _points = false;

    for (const auto& step : sizes)
    {
        DlssNrLab::Row r;
        static_cast<DlssNrLab::Step&>(r) = step;
        _shared->run.rows.push_back(r);
    }

    _failed = false;
    return true;
}

void DlssNrLab_Dx12::Want(int step)
{
    _want = step;
    _taken = 0;
}

void DlssNrLab_Dx12::Anew(int step)
{
    if (_shared == nullptr || step < 0)
        return;

    if (_largerOf[0] == step)
        _largerOf[0] = -1;

    std::lock_guard<std::mutex> lock(_shared->mutex);

    if ((size_t) step < _shared->there.size())
        _shared->there[(size_t) step] = 0;

    if ((size_t) step < _shared->tones.size())
        _shared->tones[(size_t) step] = {};
}

bool DlssNrLab_Dx12::There(int step) const
{
    const auto shared = _shared;

    if (shared == nullptr || step < 0)
        return false;

    std::lock_guard<std::mutex> lock(shared->mutex);
    return (size_t) step < shared->there.size() && shared->there[(size_t) step];
}

double DlssNrLab_Dx12::Differs(int step, int other) const
{
    const auto shared = _shared;

    if (shared == nullptr || step < 0 || other < 0)
        return -1.0;

    std::lock_guard<std::mutex> lock(shared->mutex);
    const auto& t = shared->tones;
    return (size_t) step < t.size() && (size_t) other < t.size() ? DlssNrLab::Differs(t[(size_t) step], t[(size_t) other]) : -1.0;
}

void DlssNrLab_Dx12::Copy(ID3D12GraphicsCommandList* list, ID3D12Resource* target, D3D12_RESOURCE_STATES state, Buffer& b, bool back)
{
    if (b.readable != back)
    {
        LabBarrier(list, b.r, back ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COPY_SOURCE,
                   back ? D3D12_RESOURCE_STATE_COPY_SOURCE : D3D12_RESOURCE_STATE_COPY_DEST);
        b.readable = back;
    }

    D3D12_TEXTURE_COPY_LOCATION picture {}, kept {};
    picture.pResource = target;
    picture.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    kept.pResource = b.r;
    kept.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    kept.PlacedFootprint = _layout;
    const auto during = back ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COPY_SOURCE;
    LabBarrier(list, target, state, during);
    list->CopyTextureRegion(back ? &picture : &kept, 0, 0, 0, back ? &kept : &picture, nullptr);
    LabBarrier(list, target, during, state);
}

static bool LabFits(ID3D12Resource* target, const D3D12_RESOURCE_DESC& desc)
{
    const auto d = target->GetDesc();
    return d.Width == desc.Width && d.Height == desc.Height && d.Format == desc.Format;
}

void DlssNrLab_Dx12::Take(ID3D12GraphicsCommandList* list, ID3D12Resource* target, D3D12_RESOURCE_STATES state, int at, int of, bool before)
{
    if (_want < 0 || _want >= (int) _pictures.size() || list == nullptr || target == nullptr || before != (_sizes[(size_t) _want].size == 0))
        return;

    const int k = at - (of - (int) kSeries);

    if (at < 0 || k < 0 || k >= (int) kSeries)
        return;

    if (!LabFits(target, _desc))
    {
        LOG_WARN("DLSS 5 Lab: the game changed its resolution");
        _failed = true;
        _want = -1;
        return;
    }

    Copy(list, target, state, k + 1 == (int) kSeries ? _pictures[(size_t) _want] : _series[k], false);
    _taken |= 1u << k;

    if (k + 1 == (int) kSeries)
    {
        if (_taken != (1u << kSeries) - 1)
        {
            // Frames went by without it: once more, from the beginning.
            _taken = 0;
            return;
        }

        _looked = _want;
        _want = -1;
        _wait = kLabBehind;
    }
}

void DlssNrLab_Dx12::Tick(ID3D12GraphicsCommandList* list, ID3D12Resource* target, D3D12_RESOURCE_STATES state)
{
    for (size_t i = _old.size(); i-- > 0;)
        if (--_old[i].second <= 0 && (_shared == nullptr || !_shared->working))
        {
            _old[i].first->Release();
            _old.erase(_old.begin() + (ptrdiff_t) i);
        }

    if (_wait > 0 && --_wait == 0)
        Look(_looked);

    const int show = _show;

    if (show < 0 || show >= (int) _pictures.size() || list == nullptr || target == nullptr || _pictures[(size_t) show].r == nullptr || !LabFits(target, _desc))
        return;

    {
        std::lock_guard<std::mutex> lock(_shared->mutex);

        if (!_shared->there[(size_t) show])
            return;
    }

    const int times = std::clamp(_times.load(), 1, 4);
    Buffer* larger = times > 1 ? Larger(target, show, times) : nullptr;
    Copy(list, target, state, larger != nullptr ? *larger : _pictures[(size_t) show], true);
}

DlssNrLab_Dx12::Buffer* DlssNrLab_Dx12::Larger(ID3D12Resource* target, int show, int times)
{
    const int w = (int) _desc.Width, h = (int) _desc.Height;
    const size_t pixel = (size_t) (_rowBytes / (UINT64) std::max(w, 1));
    const int cw = (w + times - 1) / times, ch = (h + times - 1) / times;
    const int x0 = std::clamp((int) (_zoomX * (float) w) - cw / 2, 0, w - cw), y0 = std::clamp((int) (_zoomY * (float) h) - ch / 2, 0, h - ch);

    if (_largerOf[0] == show && _largerOf[1] == times && _largerOf[2] == x0 && _largerOf[3] == y0)
        return &_larger[_largerAt];

    const size_t at = (_largerAt + 1) % kLarger;
    Buffer& b = _larger[at];
    ID3D12Resource* const from = _pictures[(size_t) show].r;

    if (b.r == nullptr)
    {
        ID3D12Device* device = nullptr;

        if (FAILED(target->GetDevice(IID_PPV_ARGS(&device))) || device == nullptr)
            return nullptr;

        const bool made = LabMake(device, from->GetDesc().Width, &b.r);
        device->Release();

        if (!made)
        {
            b = {};
            return nullptr;
        }
    }

    void *in = nullptr, *out = nullptr;

    if (pixel == 0 || pixel > 16 || FAILED(from->Map(0, nullptr, &in)))
        return nullptr;

    if (FAILED(b.r->Map(0, nullptr, &out)))
    {
        from->Unmap(0, nullptr);
        return nullptr;
    }

    const size_t pitch = _layout.Footprint.RowPitch;
    const uint8_t* const source = (const uint8_t*) in + _layout.Offset;
    uint8_t* const large = (uint8_t*) out + _layout.Offset;

    auto widen = [&]<typename T>(const uint8_t* row, uint8_t* to)
    {
        const T* s = (const T*) row + x0;
        T* d = (T*) to;

        for (int x = 0; x < w; ++s)
            for (int i = 0; i < times && x < w; ++i)
                d[x++] = *s;
    };

    for (int y = 0; y < h; y += times)
    {
        const uint8_t* const row = source + (size_t) (y0 + y / times) * pitch;
        uint8_t* const to = large + (size_t) y * pitch;

        if (pixel == 8)
            widen.template operator()<uint64_t>(row, to);
        else if (pixel == 4)
            widen.template operator()<uint32_t>(row, to);
        else
            for (int x = 0; x < w; ++x)
                memcpy(to + (size_t) x * pixel, row + (size_t) (x0 + x / times) * pixel, pixel);

        for (int i = 1; i < times && y + i < h; ++i)
            memcpy(to + (size_t) i * pitch, to, (size_t) _rowBytes);
    }

    b.r->Unmap(0, nullptr);
    from->Unmap(0, nullptr);
    _largerAt = at;
    _largerOf[0] = show, _largerOf[1] = times, _largerOf[2] = x0, _largerOf[3] = y0;
    return &b;
}

double DlssNrLab_Dx12::Unlike(int step, int other) const
{
    if (_shared == nullptr || step < 0 || other < 0)
        return -1.0;

    std::lock_guard<std::mutex> lock(_shared->mutex);
    const auto& t = _shared->tones;
    return (size_t) step < t.size() && (size_t) other < t.size() ? DlssNrLab::Unlike(t[(size_t) step], t[(size_t) other]) : -1.0;
}

// The pictures of a step, on a thread of its own.
void DlssNrLab_Dx12::Look(int step)
{
    if (step < 0 || step >= (int) _pictures.size() || _shared == nullptr)
        return;

    // Only to be shown.
    if (_folder.empty())
    {
        DlssNrLab::Tone tone;

        if (void* mapped = nullptr; SUCCEEDED(_pictures[(size_t) step].r->Map(0, nullptr, &mapped)) && mapped != nullptr)
        {
            const uint8_t* const data = (const uint8_t*) mapped + _layout.Offset;
            const float floor = _shared->floor;
            tone = DlssNrLab::ToneOf((int) _desc.Width, (int) _desc.Height, floor,
                                     [&](int y, float* rgb) { DlssNrShot::ReadRow(data + (size_t) y * _layout.Footprint.RowPitch, _desc.Format, (unsigned int) _desc.Width, rgb); }, _points);
            _shared->floor = tone.floor;
            _pictures[(size_t) step].r->Unmap(0, nullptr);
        }

        std::lock_guard<std::mutex> lock(_shared->mutex);

        if (_shared->tones.size() < _pictures.size())
            _shared->tones.resize(_pictures.size());

        _disagree = DlssNrLab::Differs(_shared->tones[(size_t) step], tone);
        _shared->tones[(size_t) step] = std::move(tone);
        _shared->there[(size_t) step] = 1;
        return;
    }

    std::vector<ID3D12Resource*> frames;

    for (Buffer& b : _series)
        frames.push_back(b.r);

    frames.push_back(_pictures[(size_t) step].r);
    _shared->working = true;

    std::thread(
        [shared = _shared, frames, step, size = _sizes[(size_t) step], layout = _layout, format = _desc.Format, w = (int) _desc.Width, h = (int) _desc.Height,
         folder = _folder]
        {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

            try
            {
                std::vector<std::vector<float>> lights;
                std::vector<float> row((size_t) w * 3);
                DlssNrLab::Row found;

                for (size_t i = 0; i < frames.size(); ++i)
                {
                    void* mapped = nullptr;

                    if (FAILED(frames[i]->Map(0, nullptr, &mapped)) || mapped == nullptr)
                        break;

                    const uint8_t* data = (const uint8_t*) mapped + layout.Offset;
                    const size_t pitch = layout.Footprint.RowPitch;
                    // Every second pixel is enough for what comes and goes.
                    std::vector<float> light;
                    light.reserve((size_t) ((w + 1) / 2) * ((h + 1) / 2));

                    for (int y = 0; y < h; y += 2)
                    {
                        DlssNrShot::ReadRow(data + (size_t) y * pitch, format, (unsigned int) w, row.data());

                        for (int x = 0; x < w; x += 2)
                            light.push_back(0.2126f * row[(size_t) x * 3] + 0.7152f * row[(size_t) x * 3 + 1] + 0.0722f * row[(size_t) x * 3 + 2]);
                    }

                    if (shared->floor <= 0.0f)
                    {
                        shared->floor = DlssNrLab::Floor(light);
                        shared->exposure = 0.18f * 0.02f / shared->floor;
                    }

                    for (float& l : light)
                        l = std::log2(l + shared->floor);

                    lights.push_back(std::move(light));

                    if (i + 1 == frames.size())
                    {
                        const auto picture = DlssNrLab::Read(w, h, shared->floor, [&](int y, float* rgb)
                                                             { DlssNrShot::ReadRow(data + (size_t) y * pitch, format, (unsigned int) w, rgb); });

                        if (size.size == 0)
                            shared->bare = picture;
                        else
                        {
                            auto added = DlssNrLab::AddedTo(shared->bare, picture);

                            if (DlssNrLab::Whole(size))
                                shared->whole = picture, shared->added = added;

                            DlssNrLab::Compare(shared->whole, shared->added, picture, added, found);
                        }

                        const auto name = size.size == 0            ? std::string("without-dlss5.png")
                                          : size.again              ? std::string("size-100-again.png")
                                          : size.first != size.size ? std::format("size-{:03}-first-{:03}.png", size.size, size.first)
                                                                    : std::format("size-{:03}.png", size.size);
                        DlssNrShot::Save(folder / name, data, pitch, (unsigned int) w, (unsigned int) h, format, shared->exposure);
                    }

                    const D3D12_RANGE nothing { 0, 0 };
                    frames[i]->Unmap(0, &nothing);
                }

                if (lights.size() == frames.size())
                {
                    if (size.size == 0)
                        shared->game = std::move(lights);
                    else
                        found.flicker = DlssNrLab::Flicker(shared->game, lights);
                }

                std::lock_guard<std::mutex> lock(shared->mutex);
                auto& r = shared->run.rows[(size_t) step];

                // Without DLSS 5 comes first, before there is a whole size to hold it against.
                if (size.size != 0)
                    r.light = found.light, r.tint = found.tint, r.fine = found.fine, r.detail = found.detail, r.flicker = found.flicker;

                if ((size_t) step < shared->there.size())
                    shared->there[(size_t) step] = 1;
            }
            catch (...)
            {
                LOG_WARN("DLSS 5 Lab: a picture could not be looked at");
            }

            shared->working = false;
        })
        .detach();
}

void DlssNrLab_Dx12::Steps(const std::vector<DlssNrLab::Step>& sizes)
{
    if (_shared == nullptr)
        return;

    std::lock_guard<std::mutex> lock(_shared->mutex);

    for (size_t i = 0; i < sizes.size() && i < _sizes.size(); ++i)
        _sizes[i] = sizes[i];
}

void DlssNrLab_Dx12::Cost(int step, double ms, double memory)
{
    if (_shared == nullptr || step < 0)
        return;

    std::lock_guard<std::mutex> lock(_shared->mutex);

    if ((size_t) step < _shared->run.rows.size())
        _shared->run.rows[(size_t) step].ms = ms, _shared->run.rows[(size_t) step].memory = memory;
}

void DlssNrLab_Dx12::End(bool complete)
{
    // What the pictures were taken through is not needed any more, only the pictures.
    for (Buffer& b : _series)
    {
        if (b.r != nullptr)
            _old.emplace_back(b.r, kLabBehind * 60);

        b = {};
    }

    _want = -1, _wait = 0;

    if (_shared == nullptr || !complete)
        return;

    DlssNrLab::Run run;

    {
        std::lock_guard<std::mutex> lock(_shared->mutex);
        run = _shared->run;
    }

    _shared->whole = {}, _shared->bare = {}, _shared->added = {}, _shared->game.clear();

    try
    {
        std::error_code error;
        std::filesystem::create_directories(_folder, error);
        std::ofstream f(_folder / "results.txt", std::ios::trunc);
        f << "DLSS 5 Lab 2\nwhen\t" << run.when << "\nmodel\t" << run.model << "\npasses\t" << run.passes << "\nsize\t" << run.width << '\t' << run.height
          << "\n# last pass %\tfirst pass %\tagain\tms\tGB\tlight %\ttint %\tfine detail kept %\tdetail kept %\tunsteady %\n";

        for (const auto& r : run.rows)
            f << std::format("row\t{}\t{}\t{}\t{:.3f}\t{:.2f}\t{:.2f}\t{:.2f}\t{:.2f}\t{:.2f}\t{:.3f}\n", r.size, r.first, r.again ? 1 : 0, r.ms, r.memory, r.light, r.tint,
                             r.fine, r.detail, r.flicker);
    }
    catch (...)
    {
    }

    for (const auto& r : run.rows)
        LOG_INFO("DLSS 5 Lab: {}%, first {}%{}: {:.2f} ms, light {:.1f}%, tint {:.1f}%, fine {:.1f}%, detail {:.1f}%, unsteady {:.2f}%", r.size, r.first,
                 r.again ? " again" : "", r.ms, r.light, r.tint, r.fine, r.detail, r.flicker);
}

std::vector<DlssNrLab::Step> DlssNrLab_Dx12::Pictures() const
{
    std::vector<DlssNrLab::Step> sizes;
    const auto shared = _shared;

    if (shared == nullptr)
        return sizes;

    std::lock_guard<std::mutex> lock(shared->mutex);

    for (size_t i = 0; i < shared->there.size() && i < _sizes.size(); ++i)
        if (shared->there[i])
            sizes.push_back(_sizes[i]);

    return sizes;
}

int DlssNrLab_Dx12::Step(size_t picture) const
{
    const auto shared = _shared;

    if (shared == nullptr)
        return -1;

    std::lock_guard<std::mutex> lock(shared->mutex);

    for (size_t i = 0; i < shared->there.size(); ++i)
        if (shared->there[i] && picture-- == 0)
            return (int) i;

    return -1;
}

void DlssNrLab_Dx12::LeaveOut(const std::string& folder, bool out)
{
    std::error_code error;
    const auto file = Util::DllPath().remove_filename() / "dlssnr-recordings" / folder / "left-out.txt";

    if (!out)
        std::filesystem::remove(file, error);
    else
        std::ofstream(file) << "Not counted in the averages of DLSS 5 Lab.\n";
}

std::vector<DlssNrLab::Run> DlssNrLab_Dx12::Runs()
{
    std::vector<std::pair<std::filesystem::file_time_type, DlssNrLab::Run>> found;

    try
    {
        std::error_code error;

        for (const auto& e : std::filesystem::directory_iterator(Util::DllPath().remove_filename() / "dlssnr-recordings", error))
        {
            const auto file = e.path() / "results.txt";

            if (!e.path().filename().string().starts_with("lab-") || !std::filesystem::exists(file, error))
                continue;

            std::ifstream in(file);
            std::string line;

            if (!std::getline(in, line) || (line != "DLSS 5 Lab 1" && line != "DLSS 5 Lab 2"))
                continue;

            const bool old = line == "DLSS 5 Lab 1"; // its detail was the game's as much as DLSS 5's

            DlssNrLab::Run run;
            run.folder = e.path().filename().string();
            run.out = std::filesystem::exists(e.path() / "left-out.txt", error);

            while (std::getline(in, line))
            {
                const auto tab = line.find('\t');
                const std::string key = line.substr(0, tab), rest = tab == std::string::npos ? "" : line.substr(tab + 1);
                std::istringstream v(rest);

                if (key == "when") run.when = rest;
                else if (key == "model") run.model = rest;
                else if (key == "passes") v >> run.passes;
                else if (key == "size") v >> run.width >> run.height;
                else if (key == "row")
                {
                    DlssNrLab::Row r;
                    int again = 0;

                    double unused = 0.0;
                    const bool read = old ? (bool) (v >> r.size >> again >> r.ms >> r.memory >> r.light >> r.tint >> unused >> unused >> r.flicker)
                                          : (bool) (v >> r.size >> r.first >> again >> r.ms >> r.memory >> r.light >> r.tint >> r.fine >> r.detail >> r.flicker);

                    if (old)
                        r.first = r.size > 0 ? r.size : 100;

                    if (read)
                        r.again = again != 0, run.rows.push_back(r);
                }
            }

            if (!run.rows.empty())
                found.emplace_back(std::filesystem::last_write_time(file, error), run);
        }
    }
    catch (...)
    {
    }

    std::ranges::sort(found, [](const auto& a, const auto& b) { return a.first > b.first; });
    std::vector<DlssNrLab::Run> runs;

    for (auto& f : found)
        runs.push_back(std::move(f.second));

    return runs;
}
