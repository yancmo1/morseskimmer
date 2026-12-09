// SPDX-License-Identifier: GPL-3.0-or-later
#include "cairo_display.h"
#include "gl_waterfall.h"
#include "network.h"
#include "radio.h"
#include "settings_ui.h"
#include "licenses.h"
#include "message_box.h"
#include "version.h"
#include "wx_canvas_colors.h"

#include <wx/wx.h>
#include <wx/accel.h>
#include <wx/dcbuffer.h>
#include <wx/fileconf.h>
#include <wx/filename.h>
#include <wx/intl.h>
#include <wx/listctrl.h>
#include <wx/notebook.h>
#include <wx/popupwin.h>
#include <wx/rawbmp.h>
#include <wx/spinctrl.h>
#include <wx/stdpaths.h>
#include <wx/tglbtn.h>
#include <wx/translation.h>
#include <wx/wupdlock.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <functional>
#include <future>
#include <iomanip>
#include <iterator>
#include <locale>
#include <map>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <tuple>

#ifdef __APPLE__
#include <objc/message.h>
#endif

#ifdef __linux__
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#endif

namespace {
constexpr int defaultWaterfallScale = 8;
constexpr int maxWaterfallScale = 10000;
constexpr int waterfallTopInset = 2;
constexpr int waterfallBottomInset = 8;
constexpr int mainWindowMinWidth = 620;
constexpr int transcriptFontMinPt = 9;
constexpr int transcriptFontMaxPt = 24;
constexpr int transcriptFontDefaultPt = 11;
constexpr int transcriptFontSmallPt = 11;
constexpr int transcriptFontMediumPt = 14;
constexpr int transcriptFontLargePt = 18;
constexpr int transcriptPinToleranceHz = 50;
constexpr int callsignMatchToleranceHz = 50;

void setAlwaysOnTop(wxFrame& window, bool enabled) {
    const auto style = window.GetWindowStyleFlag();
    window.SetWindowStyleFlag(enabled ? style | wxSTAY_ON_TOP : style & ~wxSTAY_ON_TOP);
#ifdef __APPLE__
    // Cocoa tool panels normally disappear when another app becomes active.
    if (window.HasFlag(wxFRAME_TOOL_WINDOW)) {
        const auto setHidesOnDeactivate = reinterpret_cast<void (*)(id, SEL, BOOL)>(objc_msgSend);
        setHidesOnDeactivate(reinterpret_cast<id>(window.GetWXWindow()),
                             sel_registerName("setHidesOnDeactivate:"), !enabled);
    }
#endif
}

void refreshTranscriptText(wxTextCtrl& control, const wxString& text, const std::vector<CallsignSpan>& spans,
                           std::vector<CallsignSpan>& previousSpans) {
    const auto previous = control.GetValue();
    const bool textChanged = previous != text;
    if (!textChanged && previousSpans == spans) return;

    const auto common = std::mismatch(previous.begin(), previous.end(), text.begin(), text.end());
    const auto textStart = static_cast<std::size_t>(std::distance(previous.begin(), common.first));
    auto styleStart = textStart;
    const auto changedSpan = std::mismatch(previousSpans.begin(), previousSpans.end(), spans.begin(), spans.end());
    if (changedSpan.first != previousSpans.end()) styleStart = std::min(styleStart, changedSpan.first->start);
    if (changedSpan.second != spans.end()) styleStart = std::min(styleStart, changedSpan.second->start);

    // Keep edits, highlighting, and the final scroll in a single redraw.
    wxWindowUpdateLocker lock(&control);
    if (textChanged) {
        const auto suffix = text.Mid(textStart);
        const auto oldEnd = control.GetLastPosition();
        if (textStart == previous.length()) {
            control.AppendText(suffix);
        } else if (oldEnd == static_cast<long>(previous.length())) {
            control.Replace(static_cast<long>(textStart), oldEnd, suffix);
        } else {
            control.ChangeValue(text);
            styleStart = 0;
        }
    }

    const auto end = control.GetLastPosition();
    if (styleStart < static_cast<std::size_t>(end)) {
        control.SetStyle(styleStart, end, wxTextAttr(control.GetForegroundColour()));
        const wxColour accent(decodedCallTextColor >> 16, (decodedCallTextColor >> 8) & 255,
                              decodedCallTextColor & 255);
        const wxTextAttr callsignStyle(accent.ChangeLightness(wxSystemSettings::GetAppearance().IsDark() ? 165 : 100));
        for (const auto& span : spans) {
            const auto spanEnd = span.start + span.length;
            if (spanEnd > styleStart) control.SetStyle(std::max(styleStart, span.start), spanEnd, callsignStyle);
        }
    }
    previousSpans = spans;
    if (textChanged) control.ShowPosition(end);
}

struct CallsignPresence {
    std::uint64_t id, generation, channelId;
    std::wstring call;
    int offset;
    std::int64_t rfHz;
    unsigned color;
    std::chrono::steady_clock::time_point lastHeard;
};

void appendTranscriptSegment(Channel& output, const Channel& segment, std::size_t start = 0) {
    if (start == segment.text.size()) return;
    if (!output.text.empty()) output.text += L'\n';
    const auto base = output.text.size();
    output.text.append(segment.text, start, std::wstring::npos);
    if (!segment.latestConfidentCall.empty()) output.latestConfidentCall = segment.latestConfidentCall;
    for (const auto span : segment.callsignSpans) {
        if (span.start >= start) output.callsignSpans.push_back({base + span.start - start, span.length});
    }
}

struct FrequencyPin {
    FrequencyPin(int offset, ReceiverMode mode, std::int64_t rfHz, std::uint64_t generation)
        : offset(offset), mode(mode), rfHz(rfHz), generation(generation) {}

    int offset;
    ReceiverMode mode;
    std::int64_t rfHz;
    std::uint64_t generation;
    std::uint64_t decoderId = 0;
    wxString status;
    Channel history{};
    std::optional<Channel> current;
    std::map<std::uint64_t, std::wstring> seen;

    void appendCurrent(Channel& output) const {
        if (!current || current->text.empty()) return;
        const auto previous = seen.find(current->id);
        const auto& text = current->text;
        const auto start = previous == seen.end() ? 0u : static_cast<std::size_t>(
            std::mismatch(text.begin(), text.end(), previous->second.begin(), previous->second.end()).first - text.begin());
        appendTranscriptSegment(output, *current, start);
    }

    void finishSegment() {
        appendCurrent(history);
        if (current) seen[current->id] = std::move(current->text);
        current.reset();
    }
};

#ifdef __linux__
wxString xdgAppDirectory(const wxString& variable, const wxString& fallback) {
    wxString base;
    if (!wxGetEnv(variable, &base) || !wxFileName::DirName(base).IsAbsolute())
        base = wxFileName::GetHomeDir() + fallback;
    return wxFileName::DirName(base).GetPathWithSep() + "morseskimmer";
}

void importLegacyFile(const wxString& source, const wxString& destination) {
    namespace fs = std::filesystem;
    const auto from = fs::u8path(source.ToStdString(wxConvUTF8));
    const auto to = fs::u8path(destination.ToStdString(wxConvUTF8));
    if (fs::exists(to) || !fs::is_regular_file(from)) return;

    const auto temporaryName = wxFileName::CreateTempFileName(destination + ".import-");
    if (temporaryName.empty()) throw std::runtime_error("Could not stage a file for the XDG directory.");
    const auto temporary = fs::u8path(temporaryName.ToStdString(wxConvUTF8));
    try {
        fs::copy_file(from, temporary, fs::copy_options::overwrite_existing);
        fs::last_write_time(temporary, fs::last_write_time(from));
        // Publish the complete file without replacing a file another instance just created.
        if (renameat2(AT_FDCWD, temporary.c_str(), AT_FDCWD, to.c_str(), RENAME_NOREPLACE) == 0)
            return;
        const auto error = errno;
        if (error == ENOSYS || error == EINVAL || error == EOPNOTSUPP)
            fs::copy_file(temporary, to, fs::copy_options::skip_existing);
        else if (error != EEXIST)
            throw fs::filesystem_error("Could not import the legacy file", from, to,
                                       std::error_code(error, std::generic_category()));
    } catch (...) {
        std::error_code ignored;
        fs::remove(temporary, ignored);
        throw;
    }
    fs::remove(temporary);
}
#endif

enum Action {
    Capture = wxID_HIGHEST + 1, Scope, Calls, Blind, Waterfall, Setup, ReadDial, Tune,
    Clear, Collapse, Bandmap, Spectrogram, TranscriptView, ToggleToolbar, ToggleMenuBar, AlwaysOnTop,
    DataFolder, EmailAuthor, Website, SourceCode, Licenses,
    FilterLabels, LabelMenu, DeleteLabels, VerifiedLabels, AllLabels, RawLabels, Show599,
    LanguageSystem, LanguageEnglish, LanguageChinese
};

void initializeTranslations(const std::string& selection) {
    wxTranslations::Set(new wxTranslations());
    const auto executableDir = wxFileName(wxStandardPaths::Get().GetExecutablePath()).GetPath();
    wxFileTranslationsLoader::AddCatalogLookupPathPrefix(executableDir + wxFILE_SEP_PATH + "locale");
    wxFileTranslationsLoader::AddCatalogLookupPathPrefix(
        executableDir + wxFILE_SEP_PATH + ".." + wxFILE_SEP_PATH + "share" + wxFILE_SEP_PATH + "locale");
#ifdef __APPLE__
    wxFileTranslationsLoader::AddCatalogLookupPathPrefix(
        wxStandardPaths::Get().GetResourcesDir() + wxFILE_SEP_PATH + "locale");
#endif
    auto* translations = wxTranslations::Get();
    const wxLanguage language = selection == "zh_CN" ? wxLANGUAGE_CHINESE_SIMPLIFIED
        : selection == "en" ? wxLANGUAGE_ENGLISH_US : wxLANGUAGE_DEFAULT;
    translations->SetLanguage(language);
    translations->AddCatalog("morseskimmer", wxLANGUAGE_ENGLISH_US);
}

void showLicenses(wxWindow* parent) {
    wxDialog dialog(parent, wxID_ANY, _("Licenses"));
    auto* layout = new wxBoxSizer(wxVERTICAL);
    auto* notebook = new wxNotebook(&dialog, wxID_ANY);
    const auto addPage = [notebook](const wxString& title, const char* text) {
        auto* contents = new wxTextCtrl(notebook, wxID_ANY, wxString::FromUTF8(text),
                                        wxDefaultPosition, wxDefaultSize,
                                        wxTE_MULTILINE | wxTE_READONLY);
        contents->SetFont(wxFontInfo(10).Family(wxFONTFAMILY_TELETYPE));
        contents->SetToolTip(_("Read the license text for this component."));
        notebook->AddPage(contents, title);
    };
    addPage(_("Morse Skimmer"), kMorseSkimmerLicense);
    addPage(_("Third-party components"), kThirdPartyLicenses);
    layout->Add(notebook, 1, wxEXPAND | wxALL, dialog.FromDIP(8));
    layout->Add(dialog.CreateButtonSizer(wxOK), 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM,
                dialog.FromDIP(8));
    notebook->SetToolTip(_("Switch between the Morse Skimmer license and third-party licenses."));
    if (auto* button = dialog.FindWindow(wxID_OK)) button->SetToolTip(_("Close the license viewer."));
    dialog.SetSizer(layout);
    dialog.SetClientSize(dialog.FromDIP(wxSize(760, 560)));
    dialog.CentreOnParent();
    dialog.ShowModal();
}

void showAbout(wxWindow* parent) {
    wxDialog dialog(parent, wxID_ANY, _("About Morse Skimmer"));
    const auto* details = wxTRANSLATE(
        "Morse Skimmer %s\nCopyright © 2026 Gong BI1XJT <BI1XJT@rad1o.cn>\nGPL-3.0-or-later · CW decoding by libmorsedec");
    const auto text = wxString::Format(wxGetTranslation(wxString::FromUTF8(details)), wxString::FromUTF8(MS_VERSION));
    auto* layout = new wxBoxSizer(wxVERTICAL);
    const int margin = dialog.FromDIP(12);
    layout->Add(new wxStaticText(&dialog, wxID_ANY, text), 0, wxALL, margin);
    layout->Add(dialog.CreateButtonSizer(wxOK), 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, margin);
    dialog.SetSizerAndFit(layout);
    dialog.CentreOnParent();
    dialog.ShowModal();
}

struct Tool {
    int action;
    const char* label;
};
constexpr Tool tools[] = {
    {Capture, "Receiver"}, {Scope, "Scope"}, {Calls, "Callsigns"}, {Blind, "Blind"},
    {Waterfall, "Waterfall"}, {Setup, "Settings"}, {Tune, "Tune"}, {Clear, "Reset"}
};

void ink(cairo_t* cr, unsigned rgb) {
    cairo_set_source_rgb(cr, ((rgb >> 16) & 255) / 255.0, ((rgb >> 8) & 255) / 255.0, (rgb & 255) / 255.0);
}

void drawToolIcon(cairo_t* cr, int action, int x, int y, bool running) {
    cairo_save(cr);
    cairo_translate(cr, x, y);
    cairo_set_line_width(cr, 1.5);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    ink(cr, action == DeleteLabels ? 0xb92932 : (action == Clear ? 0x9c4239 : 0x236e66));
    auto path = [&](std::initializer_list<std::pair<int, int>> points) {
        auto point = points.begin();
        cairo_move_to(cr, point->first, point->second);
        while (++point != points.end()) cairo_line_to(cr, point->first, point->second);
    };
    switch (action) {
    case Capture:
        if (running) cairo_rectangle(cr, 3, 3, 10, 10);
        else { path({{4, 2}, {13, 8}, {4, 14}}); cairo_close_path(cr); }
        cairo_fill(cr);
        break;
    case Scope:
        path({{1, 13}, {5, 10}, {8, 2}, {11, 11}, {15, 7}});
        break;
    case Calls:
        cairo_rectangle(cr, 3, 1, 10, 14);
        path({{5, 5}, {11, 5}});
        path({{5, 8}, {11, 8}});
        path({{5, 11}, {9, 11}});
        break;
    case Blind:
        path({{0, 8}, {4, 4}, {8, 3}, {12, 4}, {16, 8}, {12, 12}, {8, 13}, {4, 12}, {0, 8}});
        path({{2, 14}, {14, 2}});
        break;
    case Waterfall:
        path({{1, 3}, {15, 3}});
        path({{1, 8}, {15, 8}});
        path({{1, 13}, {15, 13}});
        cairo_rectangle(cr, 5, 1, 1, 4);
        cairo_rectangle(cr, 10, 6, 1, 4);
        cairo_rectangle(cr, 7, 11, 1, 4);
        break;
    case Setup:
        cairo_rectangle(cr, 1, 5, 14, 9);
        path({{3, 5}, {13, 1}});
        path({{3, 8}, {8, 8}});
        cairo_move_to(cr, 13, 10);
        cairo_arc(cr, 11, 10, 2, 0, 6.2831853);
        break;
    case Tune:
        cairo_arc(cr, 8, 8, 4, 0, 6.2831853);
        path({{8, 0}, {8, 5}});
        path({{8, 11}, {8, 16}});
        path({{0, 8}, {5, 8}});
        path({{11, 8}, {16, 8}});
        break;
    case FilterLabels:
        path({{2, 2}, {8, 2}, {15, 9}, {9, 15}, {2, 8}, {2, 2}});
        cairo_move_to(cr, 6.5, 5);
        cairo_arc(cr, 5.5, 5, 1, 0, 6.2831853);
        break;
    case LabelMenu:
        path({{2, 4}, {14, 4}});
        path({{2, 8}, {14, 8}});
        path({{2, 12}, {14, 12}});
        break;
    case DeleteLabels:
        cairo_set_line_width(cr, 2);
        [[fallthrough]];
    case Clear:
        path({{3, 3}, {13, 13}});
        path({{13, 3}, {3, 13}});
        break;
    }
    cairo_stroke(cr);
    cairo_restore(cr);
}

wxBitmap toolBitmap(int action, bool running = false) {
    auto* surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 22, 22);
    auto* cr = cairo_create(surface);
    drawToolIcon(cr, action, 3, 3, running);
    cairo_destroy(cr);
    cairo_surface_flush(surface);
    wxImage image(22, 22);
    image.InitAlpha();
    const auto* data = cairo_image_surface_get_data(surface);
    const auto stride = cairo_image_surface_get_stride(surface);
    for (int y = 0; y < 22; ++y) {
        const auto* row = reinterpret_cast<const std::uint32_t*>(data + y * stride);
        for (int x = 0; x < 22; ++x) {
            const auto pixel = row[x];
            const auto alpha = pixel >> 24;
            image.SetAlpha(x, y, alpha);
            if (alpha) image.SetRGB(x, y, ((pixel >> 16) & 255) * 255 / alpha,
                                   ((pixel >> 8) & 255) * 255 / alpha, (pixel & 255) * 255 / alpha);
        }
    }
    cairo_surface_destroy(surface);
    return wxBitmap(image);
}

class Chart final : public wxPanel {
public:
    using Draw = std::function<void(cairo_t*, int, int, CanvasColors)>;

    Chart(wxWindow* parent, Draw draw) : wxPanel(parent), draw_(std::move(draw)) {
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        Bind(wxEVT_PAINT, &Chart::paint, this);
    }

private:
    void paint(wxPaintEvent&) {
        wxAutoBufferedPaintDC dc(this);
        const auto size = GetClientSize();
        if (size.x <= 0 || size.y <= 0) return;
        if (size != size_) {
            surface_.reset(cairo_image_surface_create(CAIRO_FORMAT_RGB24, size.x, size.y));
            bitmap_ = wxBitmap(size.x, size.y, 24);
            size_ = size;
        }
        if (!surface_ || cairo_surface_status(surface_.get()) != CAIRO_STATUS_SUCCESS || !bitmap_.IsOk()) {
            dc.SetBackground(wxBrush(GetBackgroundColour()));
            dc.Clear();
            return;
        }
        auto* cr = cairo_create(surface_.get());
        const auto colors = canvasColors(*this);
        ink(cr, colors.background);
        cairo_paint(cr);
        draw_(cr, size.x, size.y, colors);
        cairo_destroy(cr);
        cairo_surface_flush(surface_.get());
        const auto* data = cairo_image_surface_get_data(surface_.get());
        const auto stride = cairo_image_surface_get_stride(surface_.get());
        {
            wxNativePixelData pixels(bitmap_);
            if (pixels) {
                wxNativePixelData::Iterator row(pixels);
                for (int y = 0; y < size.y; ++y) {
                    auto out = row;
                    const auto* in = reinterpret_cast<const std::uint32_t*>(data + y * stride);
                    for (int x = 0; x < size.x; ++x, ++out) {
                        out.Red() = static_cast<unsigned char>(in[x] >> 16);
                        out.Green() = static_cast<unsigned char>(in[x] >> 8);
                        out.Blue() = static_cast<unsigned char>(in[x]);
                    }
                    row.OffsetY(pixels, 1);
                }
            } else {
                wxImage image(size.x, size.y);
                auto* out = image.GetData();
                for (int y = 0; y < size.y; ++y) {
                    const auto* in = reinterpret_cast<const std::uint32_t*>(data + y * stride);
                    for (int x = 0; x < size.x; ++x) {
                        *out++ = static_cast<unsigned char>(in[x] >> 16);
                        *out++ = static_cast<unsigned char>(in[x] >> 8);
                        *out++ = static_cast<unsigned char>(in[x]);
                    }
                }
                bitmap_ = wxBitmap(image);
            }
        }
        dc.DrawBitmap(bitmap_, 0, 0);
    }

    Draw draw_;
    wxSize size_;
    std::unique_ptr<cairo_surface_t, decltype(&cairo_surface_destroy)> surface_{nullptr, cairo_surface_destroy};
    wxBitmap bitmap_;
};

wxString radioName(RadioBackend backend) {
    switch (backend) {
    case RadioBackend::Rigctld: return "rigctld";
    case RadioBackend::Flrig: return "FLrig";
    case RadioBackend::OmniRig: return "OmniRig";
    case RadioBackend::N1mm: return _("N1MM UDP Broadcast");
    default: return _("CAT off");
    }
}

class InputLevelMeter final : public wxPanel {
public:
    explicit InputLevelMeter(wxStatusBar* parent) : wxPanel(parent, wxID_ANY) {
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        SetFont(parent->GetFont());
        SetCursor(wxCursor(wxCURSOR_HAND));
        SetToolTip(_("Peak input level in dBFS. Yellow starts at -12 dBFS, red at -3 dBFS. "
                     "CLIP indicates a full-scale sample. Click to adjust digital gain."));
        Bind(wxEVT_PAINT, &InputLevelMeter::paint, this);
    }

    void update(Receiver::InputLevel input, bool running) {
        const auto now = Clock::now();
        const auto seconds = std::chrono::duration<float>(now - updatedAt_).count();
        updatedAt_ = now;
        if (!running) clipUntil_ = {};
        else if (input.clipped) clipUntil_ = now + std::chrono::seconds(1);
        const bool clipped = now < clipUntil_;
        const float peakDb = 20.0f * std::log10(std::max(1, input.peak) / 32768.0f);
        const float level = running ? std::max({floorDb, peakDb, levelDb_ - 30.0f * seconds}) : floorDb;
        if (level == levelDb_ && clipped == clipped_) return;
        levelDb_ = level;
        clipped_ = clipped;
        Refresh(false);
    }

private:
    using Clock = std::chrono::steady_clock;
    static constexpr float floorDb = -60.0f;

    void paint(wxPaintEvent&) {
        wxAutoBufferedPaintDC dc(this);
        const auto background = GetParent()->GetBackgroundColour();
        const auto foreground = GetParent()->GetForegroundColour();
        dc.SetBackground(wxBrush(background));
        dc.Clear();
        dc.SetFont(GetFont());
        dc.SetTextForeground(foreground);
        dc.SetPen(*wxTRANSPARENT_PEN);

        const auto size = GetClientSize();
        const auto inputLabel = _("Input");
        const auto clipLabel = _("CLIP");
        const auto label = dc.GetTextExtent(inputLabel);
        const auto clip = dc.GetTextExtent(clipLabel);
        const int gap = FromDIP(5);
        const int left = gap + label.x + gap;
        const int right = size.x - clip.x - 3 * gap;
        const int barHeight = FromDIP(8);
        const int top = (size.y - barHeight) / 2;
        if (right <= left || top < 0) return;
        dc.DrawText(inputLabel, gap, (size.y - label.y) / 2);
        const wxColour track((3 * background.Red() + foreground.Red()) / 4,
                             (3 * background.Green() + foreground.Green()) / 4,
                             (3 * background.Blue() + foreground.Blue()) / 4);
        dc.SetBrush(wxBrush(track));
        dc.DrawRectangle(left, top, right - left, barHeight);

        const auto xAt = [=](float db) {
            return left + static_cast<int>(std::lround((db - floorDb) / -floorDb * (right - left)));
        };
        const auto fill = [&](float low, float high, const wxColour& color) {
            const int start = xAt(low);
            const int end = xAt(std::min(high, levelDb_));
            if (end <= start) return;
            dc.SetBrush(wxBrush(color));
            dc.DrawRectangle(start, top, end - start, barHeight);
        };
        fill(floorDb, -12.0f, wxColour(45, 171, 100));
        fill(-12.0f, -3.0f, wxColour(231, 185, 50));
        fill(-3.0f, 0.0f, wxColour(230, 76, 76));
        if (clipped_) {
            dc.SetBrush(wxBrush(wxColour(173, 35, 49)));
            dc.DrawRectangle(right + gap, (size.y - clip.y) / 2, clip.x + gap, clip.y);
            dc.SetTextForeground(*wxWHITE);
            dc.DrawText(clipLabel, right + gap + gap / 2, (size.y - clip.y) / 2);
        }
    }

    Clock::time_point updatedAt_{Clock::now()}, clipUntil_{};
    float levelDb_ = floorDb;
    bool clipped_ = false;
};

// Small popup for the transcript "Aa" button. A transient popup, not a
// dialog: it closes on an outside click or Escape, and OnDismiss destroys
// it (delayed, so it is safe while events are still in flight), so the
// caller just creates it with new and shows it. Every button goes through
// the same set-size callback as the old A-/A+ buttons, so sizing, clamping
// and saving stay in one place.
class TranscriptFontPopup final : public wxPopupTransientWindow {
public:
    TranscriptFontPopup(wxWindow* parent, std::function<int()> size, std::function<void(int)> setSize)
        : wxPopupTransientWindow(parent, wxBORDER_SIMPLE), size_(std::move(size)),
          setSize_(std::move(setSize)) {
        auto* layout = new wxBoxSizer(wxVERTICAL);
        const int margin = FromDIP(10);
        layout->Add(new wxStaticText(this, wxID_ANY, _("Text Size")), 0, wxLEFT | wxRIGHT | wxTOP, margin);

        auto* sizeRow = new wxBoxSizer(wxHORIZONTAL);
        smallerButton_ = new wxButton(this, wxID_ANY, _("-"));
        // Keep - / + narrow: macOS gives buttons a wide default size, and
        // a wide popup runs off the right edge of the window.
        smallerButton_->SetMinSize(wxSize(FromDIP(28), wxDefaultCoord));
        smallerButton_->SetToolTip(_("Make the decoded text smaller."));
        smallerButton_->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { change(size_() - 1); });
        sizeRow->Add(smallerButton_, 0, wxRIGHT, FromDIP(6));
        sizeLabel_ = new wxStaticText(this, wxID_ANY, "", wxDefaultPosition, wxDefaultSize,
                                      wxALIGN_CENTRE_HORIZONTAL);
        sizeRow->Add(sizeLabel_, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(6));
        largerButton_ = new wxButton(this, wxID_ANY, _("+"));
        largerButton_->SetMinSize(wxSize(FromDIP(28), wxDefaultCoord));
        largerButton_->SetToolTip(_("Make the decoded text larger."));
        largerButton_->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { change(size_() + 1); });
        sizeRow->Add(largerButton_, 0, wxRIGHT, FromDIP(6));
        auto* resetButton = new wxButton(this, wxID_ANY, _("Reset"));
        resetButton->SetToolTip(_("Back to the default text size."));
        resetButton->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { change(transcriptFontDefaultPt); });
        sizeRow->Add(resetButton, 0);
        layout->Add(sizeRow, 0, wxLEFT | wxRIGHT | wxTOP, margin);

        auto* presetRow = new wxBoxSizer(wxHORIZONTAL);
        smallButton_ = new wxButton(this, wxID_ANY, _("Small"));
        smallButton_->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { change(transcriptFontSmallPt); });
        presetRow->Add(smallButton_, 0, wxRIGHT, FromDIP(6));
        mediumButton_ = new wxButton(this, wxID_ANY, _("Medium"));
        mediumButton_->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { change(transcriptFontMediumPt); });
        presetRow->Add(mediumButton_, 0, wxRIGHT, FromDIP(6));
        largeButton_ = new wxButton(this, wxID_ANY, _("Large"));
        largeButton_->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { change(transcriptFontLargePt); });
        presetRow->Add(largeButton_, 0);
        layout->Add(presetRow, 0, wxALL, margin);

        SetSizer(layout);
        layout->Fit(this);
        refresh();
    }

    // Label and buttons after a size change. The preset that matches the
    // current size is disabled, so it reads as the active one. A size set
    // with - / + that matches no preset leaves all three enabled.
    void refresh() {
        const int current = size_();
        sizeLabel_->SetLabel(wxString::Format(_("%d pt"), current));
        smallerButton_->Enable(current > transcriptFontMinPt);
        largerButton_->Enable(current < transcriptFontMaxPt);
        smallButton_->Enable(current != transcriptFontSmallPt);
        mediumButton_->Enable(current != transcriptFontMediumPt);
        largeButton_->Enable(current != transcriptFontLargePt);
        Layout();
    }

protected:
    // Called when the popup goes away for any reason other than a direct
    // Dismiss() call (outside click, focus loss, Escape). Destroy it, so
    // opening the popup again does not leave hidden copies behind.
    void OnDismiss() override { Destroy(); }

private:
    void change(int size) {
        setSize_(size);
        refresh();
    }

    std::function<int()> size_;
    std::function<void(int)> setSize_;
    wxButton* smallerButton_ = nullptr;
    wxButton* largerButton_ = nullptr;
    wxButton* smallButton_ = nullptr;
    wxButton* mediumButton_ = nullptr;
    wxButton* largeButton_ = nullptr;
    wxStaticText* sizeLabel_ = nullptr;
};

class MainWindow final : public wxFrame {
public:
    MainWindow() : wxFrame(nullptr, wxID_ANY, "Morse Skimmer", wxDefaultPosition, wxSize(900, 590)), timer_(this) {
        SetMinSize(wxSize(mainWindowMinWidth, wxDefaultCoord));
        loadSettings();
        initializeTranslations(settings_.misc.language);
        SetTitle(_("Morse Skimmer") + " " + wxString::FromUTF8(MS_VERSION));
        receiver_.setInputGainDb(inputGainDb_);
        display_.configure(appearance_);
        createMenu();
        auto* body = new wxPanel(this);
        // Double-buffer the main panel on Windows: without this, moving
        // the transcript pane during a window drag leaves a trail of
        // half-painted headers behind.
        body->SetDoubleBuffered(true);
        auto* col = new wxBoxSizer(wxVERTICAL);
        body->SetSizer(col);
        createToolbar();
        createBandmapToolbar(body, col);
        chart_ = new WaterfallCanvas(body, display_, [this](auto* cr, CanvasColors colors) {
            display_.paintOverlay(cr, plot_, waterfallBand_, channels_, liveId(), receiver_.running(),
                                  labelOptions(), colors);
        });
        chart_->SetMinSize(wxSize(wxDefaultCoord, FromDIP(36)));
        chart_->SetToolTip(_("Click the left scroll indicator to jump to a frequency. Right-drag, drag the ruler, or scroll to pan. Click a signal to open its transcript, or Shift-click to pin a frequency."));
        col->Add(chart_, 1, wxEXPAND);
        chart_->Bind(wxEVT_SIZE, [this](wxSizeEvent& e) {
            updateView(e.GetSize().x, e.GetSize().y);
            chart_->Refresh(false);
            e.Skip();
        });
        chart_->Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent& e) { clickChart(e); });
        chart_->Bind(wxEVT_RIGHT_DOWN, [this](wxMouseEvent& e) { startPan(e); });
        const auto stopPan = [this](wxMouseEvent& e) {
            if (!dragY_ || e.GetButton() != dragButton_) return;
            dragY_.reset();
            if (chart_->HasCapture()) chart_->ReleaseMouse();
        };
        chart_->Bind(wxEVT_LEFT_UP, stopPan);
        chart_->Bind(wxEVT_RIGHT_UP, stopPan);
        chart_->Bind(wxEVT_MOUSE_CAPTURE_LOST, [this](wxMouseCaptureLostEvent&) { dragY_.reset(); });
        chart_->Bind(wxEVT_MOTION, [this](wxMouseEvent& e) {
            if (!dragY_ || e.GetY() == *dragY_) return;
            const int pixels = e.GetY() - *dragY_;
            dragY_ = e.GetY();
            pan(pixels);
        });
        chart_->Bind(wxEVT_MOUSEWHEEL, [this](wxMouseEvent& e) {
            wheel_ += e.GetWheelRotation();
            const int delta = e.GetWheelDelta();
            if (delta && std::abs(wheel_) >= delta) {
                pan(wheel_ / delta * 30);
                wheel_ %= delta;
            }
        });

        transcriptPane_ = new wxPanel(body);
        transcriptPane_->SetDoubleBuffered(true);
        auto* transcriptLayout = new wxBoxSizer(wxVERTICAL);
        auto* transcriptHeader = new wxBoxSizer(wxHORIZONTAL);
        transcriptDetails_ = new wxStaticText(transcriptPane_, wxID_ANY, "", wxDefaultPosition, wxDefaultSize,
                                              wxST_ELLIPSIZE_END);
        transcriptHeader->Add(transcriptDetails_, 1, wxALIGN_CENTER_VERTICAL);
        pinButton_ = new wxButton(transcriptPane_, wxID_ANY, _("Pin frequency"));
        pinButton_->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
            if (frequencyPin_) clearFrequencyPin();
            else if (transcript_) pinFrequency(transcript_->hz, transcriptRfHz_, &*transcript_);
        });
        transcriptHeader->Add(pinButton_, 0, wxLEFT, 6);
        followVfoButton_ = new wxToggleButton(transcriptPane_, wxID_ANY, _("Follow VFO"));
        followVfoButton_->SetToolTip(_("Follow the radio's VFO frequency in the transcript as you tune."));
        followVfoButton_->Bind(wxEVT_TOGGLEBUTTON, [this](wxCommandEvent& event) { setVfoFollow(event.IsChecked()); });
        transcriptHeader->Add(followVfoButton_, 0, wxLEFT, 6);
        transcriptQsyButton_ = new wxButton(transcriptPane_, wxID_ANY, _("QSY"));
        transcriptQsyButton_->SetToolTip(_("Tune the radio to the transcript frequency."));
        transcriptQsyButton_->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { qsy(transcriptFrequency(), this); });
        transcriptHeader->Add(transcriptQsyButton_, 0, wxLEFT, 6);
        transcriptFontMenuButton_ = new wxButton(transcriptPane_, wxID_ANY, wxGetTranslation(wxString::FromUTF8("Aa \xE2\x96\xBE")));
        transcriptFontMenuButton_->SetToolTip(_("Change the decoded text size."));
        transcriptFontMenuButton_->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { showTranscriptFontPopup(); });
        transcriptHeader->Add(transcriptFontMenuButton_, 0, wxLEFT, 6);
        transcriptLayout->Add(transcriptHeader, 0, wxEXPAND | wxBOTTOM, 4);
        transcriptText_ = new wxTextCtrl(transcriptPane_, wxID_ANY, {}, wxDefaultPosition, wxDefaultSize,
                                        wxTE_MULTILINE | wxTE_READONLY | wxTE_RICH2);
        applyTranscriptFontSize();
        transcriptText_->SetToolTip(_("Live decoded text for the selected signal. Focus this text to hold a readable snapshot."));
        transcriptText_->Bind(wxEVT_MOUSEWHEEL, [this](wxMouseEvent& e) {
            transcriptText_->SetFocus();
            e.Skip();
        });
        transcriptText_->Bind(wxEVT_KILL_FOCUS, [this](wxFocusEvent& e) {
            updateTranscript(true);
            e.Skip();
        });
        transcriptLayout->Add(transcriptText_, 1, wxEXPAND);
        transcriptPane_->SetSizer(transcriptLayout);
        col->Add(transcriptPane_, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 10);
        auto* root = new wxBoxSizer(wxVERTICAL);
        root->Add(body, 1, wxEXPAND);
        SetSizer(root);
        updateTranscript(true);
        auto* statusBar = CreateStatusBar(5);
        const int widths[] = {FromDIP(140), FromDIP(120), -1, FromDIP(110), FromDIP(148)};
        SetStatusWidths(5, widths);
        inputMeter_ = new InputLevelMeter(statusBar);
        inputMeter_->Bind(wxEVT_LEFT_UP, [this](wxMouseEvent&) { showInputGain(); });
        const auto positionMeter = [this, statusBar] {
            wxRect rect;
            if (statusBar->GetFieldRect(4, rect)) inputMeter_->SetSize(rect);
        };
        statusBar->Bind(wxEVT_SIZE, [statusBar, positionMeter](wxSizeEvent& event) {
            event.Skip();
            statusBar->CallAfter(positionMeter);
        });
        positionMeter();
        setWindowTransitions(*this, settings_.misc.disableAnimation);
        try {
            masterCalls_ = readMasterCalls(settings_.calls);
        } catch (const std::exception& error) {
            message_ = wxGetTranslation(wxString::FromUTF8(error.what()));
        }
        try {
            network_.configure(settings_.network, settings_.operatorInfo);
        } catch (const std::exception& error) {
            message_ = wxGetTranslation(wxString::FromUTF8(error.what()));
        }
        status();
        Bind(wxEVT_TIMER, [this](wxTimerEvent&) { tick(); }, timer_.GetId());
        timer_.Start(15);
    }

    ~MainWindow() override {
        timer_.Stop();
        transcriptText_->SetEvtHandlerEnabled(false);
    }

private:
    void createMenu() {
        auto* file = new wxMenu;
        file->AppendCheckItem(Capture, _("&Start / Stop Receiver\tF2"), _("Start or stop audio capture and CW decoding."));
        auto* languages = new wxMenu;
        languages->AppendRadioItem(LanguageSystem, _("System default"), _("Follow the operating system language."));
        languages->AppendRadioItem(LanguageEnglish, _("English"), _("Use the English interface."));
        languages->AppendRadioItem(LanguageChinese, _("Simplified Chinese"), _("Use the Simplified Chinese interface."));
        file->AppendSubMenu(languages, _("Language"));
        file->AppendSeparator();
        file->Append(wxID_EXIT, _("E&xit"), _("Close Morse Skimmer."));
        auto* view = new wxMenu;
        view->AppendCheckItem(Bandmap, _("&Bandmap"), _("Show or hide callsign labels beside the waterfall."));
        view->AppendCheckItem(Spectrogram, _("S&pectrogram"), _("Show or hide the spectrogram."));
        view->AppendCheckItem(TranscriptView, _("&Transcript"), _("Show or hide the transcript pane."));
        view->AppendCheckItem(ToggleToolbar, _("Too&lbar"), _("Show or hide the main toolbar."));
#ifndef __WXOSX__
        view->AppendCheckItem(ToggleMenuBar, _("&Menu Bar"), _("Show or hide the main menu bar."));
#endif
        view->AppendCheckItem(Scope, _("Band &Scope\tF3"), _("Show or hide the separate band scope window."));
        view->AppendCheckItem(Calls, _("&Callsigns\tF4"), _("Show or hide the decoded callsign list."));
        view->AppendSeparator();
        view->Append(Waterfall, _("&Waterfall Settings..."), _("Adjust the waterfall frequency scale and appearance."));
        view->Append(Setup, _("&Settings..."), _("Configure receiver, audio, radio control, and decoding options."));
        view->AppendCheckItem(AlwaysOnTop, _("Always on &Top"), _("Keep Morse Skimmer windows above other windows."));
        auto* commands = new wxMenu;
        commands->Append(ReadDial, _("&Read Dial Frequency"), _("Read the radio's current dial frequency."));
        commands->Append(Tune, _("&Tune at...\tCtrl+F"), _("Enter a frequency in hertz and tune the radio."));
        commands->AppendCheckItem(Blind, _("&Blind Mode"), _("Pause decoding while keeping the waterfall and scope active."));
        commands->Append(Collapse, _("Close &Transcript\tEscape"), _("Close the selected signal transcript."));
        commands->Append(Clear, _("R&eset Decode Session"), _("Clear decoded signals and restart signal detection."));
        auto* help = new wxMenu;
        help->Append(DataFolder, _("&Data Folder"), _("Open the folder containing callsign data files."));
        help->AppendSeparator();
        help->Append(EmailAuthor, _("Email the &Author"), _("Open an email to the Morse Skimmer author."));
        help->Append(Website, _("&Website"), _("Open the Morse Skimmer project website."));
        help->Append(SourceCode, _("Source &Code"), _("Open the Morse Skimmer source repository."));
        help->Append(Licenses, _("&Licenses"), _("View Morse Skimmer and third-party license texts."));
        help->AppendSeparator();
        help->Append(wxID_ABOUT, _("&About Morse Skimmer"), _("Show the application version and project information."));
        auto* bar = new wxMenuBar;
        bar->Append(file, _("&File"));
        bar->Append(view, _("&View"));
        bar->Append(commands, _("&Commands"));
        bar->Append(help, _("&Help"));
        SetMenuBar(bar);
        Bind(wxEVT_MENU, [this](wxCommandEvent& e) { perform(e.GetId()); });
        Bind(wxEVT_CHAR_HOOK, [this](wxKeyEvent& event) {
            const auto key = event.GetKeyCode();
            if (hiddenMenuBar_ && !event.ControlDown() && !event.ShiftDown() && !event.MetaDown() &&
                (key == WXK_ALT || (key == WXK_F10 && !event.AltDown()))) {
                SetMenuBar(hiddenMenuBar_.release());
                SetAcceleratorTable(wxNullAcceleratorTable);
                SendSizeEvent();
                status();
            }
            event.Skip();
        });
    }

    void hideMenuBar() {
        auto* bar = GetMenuBar();
        if (!bar) return;
        wxMessageDialog confirm(this, _("After hiding the menu bar, press Alt or F10 in the main window to show it again."),
                                _("Hide Menu Bar"), wxYES_NO | wxNO_DEFAULT | messageIcon(wxICON_WARNING));
        confirm.SetYesNoLabels(_("Hide Menu Bar"), _("Keep Menu Bar"));
        if (confirm.ShowModal() != wxID_YES) return;

        std::vector<wxAcceleratorEntry> shortcuts;
        for (const int id : {Capture, Scope, Calls, Tune, Collapse}) {
            const std::unique_ptr<wxAcceleratorEntry> shortcut(bar->FindItem(id)->GetAccel());
            if (shortcut) {
                shortcut->Set(shortcut->GetFlags(), shortcut->GetKeyCode(), id);
                shortcuts.push_back(*shortcut);
            }
        }
        SetMenuBar(nullptr);
        hiddenMenuBar_.reset(bar);
        if (!shortcuts.empty())
            SetAcceleratorTable(wxAcceleratorTable(static_cast<int>(shortcuts.size()), shortcuts.data()));
        SendSizeEvent();
    }

    void loadSettings() {
        const auto legacyDir = wxStandardPaths::Get().GetUserLocalDataDir();
#ifdef __linux__
        const auto configDir = xdgAppDirectory("XDG_CONFIG_HOME", "/.config");
        dataDir_ = xdgAppDirectory("XDG_DATA_HOME", "/.local/share");
        for (const auto& dir : {configDir, dataDir_}) {
            if (!wxFileName::DirExists(dir) && !wxFileName::Mkdir(dir, 0700, wxPATH_MKDIR_FULL) &&
                !wxFileName::DirExists(dir))
                throw std::runtime_error("Could not create " + dir.ToStdString(wxConvUTF8) + ".");
        }
        importLegacyFile(legacyDir + "/settings.ini", configDir + "/settings.ini");
        importLegacyFile(legacyDir + "/SuperCheckPartial.scp", dataDir_ + "/SuperCheckPartial.scp");
        importLegacyFile(legacyDir + "/Master.dta", dataDir_ + "/Master.dta");
#else
        const auto& configDir = legacyDir;
        dataDir_ = legacyDir;
        wxFileName::Mkdir(dataDir_, wxS_DIR_DEFAULT, wxPATH_MKDIR_FULL);
#endif
        config_ = std::make_unique<wxFileConfig>("Morse Skimmer", "", configDir + wxFILE_SEP_PATH + "settings.ini",
                                                 "", wxCONFIG_USE_LOCAL_FILE);
        settings_ = readAppSettings(*config_);
        inputGainDb_ = std::clamp(config_->ReadLong("/Receiver/InputGainDb", 0),
                                  static_cast<long>(Receiver::minInputGainDb),
                                  static_cast<long>(Receiver::maxInputGainDb));
        auto slider = [this](const wxString& name) {
            return static_cast<int>(std::clamp(config_->ReadLong("/Waterfall/" + name, 50), 0L, 100L));
        };
        appearance_ = {slider("Brightness"), slider("Contrast"), slider("Gamma"),
                       config_->ReadBool("/Waterfall/Color", true)};
        waterfallHzPerPixel_ = static_cast<int>(std::clamp(
            config_->ReadLong("/Waterfall/HzPerPixel", defaultWaterfallScale), 1L,
            static_cast<long>(maxWaterfallScale)));
        transcriptFontSize_ = static_cast<int>(std::clamp(
            config_->ReadLong("/Transcript/FontSize", transcriptFontDefaultPt),
            static_cast<long>(transcriptFontMinPt), static_cast<long>(transcriptFontMaxPt)));
    }

    void applyTranscriptFontSize() {
        if (!transcriptText_) return;
        transcriptText_->SetFont(wxFontInfo(transcriptFontSize_).Family(wxFONTFAMILY_TELETYPE));
        transcriptText_->SetMinSize(wxSize(wxDefaultCoord, 2 * transcriptText_->GetCharHeight() + FromDIP(8)));
        if (transcriptPane_) transcriptPane_->Layout();
    }

    // Opens the Aa popup under the Aa button. The popup closes itself on
    // an outside click or Escape. The Aa button sits at the right edge of
    // the window, so the popup is right-aligned to it: its right edge lines
    // up with the button's right edge, instead of its left edge lining up
    // with the button's left edge and running off the right of the window.
    // Do not use Position() for this: its second argument is the size of
    // the button the popup is anchored to, not the popup size, so passing
    // the popup size there shifted the popup right and down by its own
    // width and height. Place it by hand with Move() instead, then clamp
    // it to the screen, flipping above the button if there is no room below.
    void showTranscriptFontPopup() {
        if (!transcriptFontMenuButton_) return;
        auto* popup = new TranscriptFontPopup(
            this, [this] { return transcriptFontSize_; },
            [this](int size) { setTranscriptFontSize(size); });
        const wxSize popupSize = popup->GetSize();
        const wxPoint buttonPos = transcriptFontMenuButton_->GetScreenPosition();
        const wxSize buttonSize = transcriptFontMenuButton_->GetSize();
        wxPoint origin(buttonPos.x + buttonSize.x - popupSize.x,
                       buttonPos.y + buttonSize.y);
        const wxRect screen = wxGetClientDisplayRect();
        if (origin.x < screen.x) origin.x = screen.x;
        if (origin.x + popupSize.x > screen.GetRight())
            origin.x = screen.GetRight() - popupSize.x;
        if (origin.y + popupSize.y > screen.GetBottom())
            origin.y = buttonPos.y - popupSize.y;
        popup->Move(origin);
        popup->Popup();
    }

    void setTranscriptFontSize(int size) {
        const int clamped = std::clamp(size, transcriptFontMinPt, transcriptFontMaxPt);
        if (clamped == transcriptFontSize_) return;
        transcriptFontSize_ = clamped;
        applyTranscriptFontSize();
        config_->Write("/Transcript/FontSize", static_cast<long>(transcriptFontSize_));
        if (!config_->Flush()) {
            message_ = _("Could not save transcript font size.");
            status();
        }
        updateHeightLimit(true);
    }

    bool capturing() const { return receiver_.running() || connectingTci_; }

    void showInputGain() {
        wxDialog dialog(this, wxID_ANY, _("Input Gain"));
        setWindowTransitions(dialog, settings_.misc.disableAnimation);
        auto* layout = new wxBoxSizer(wxVERTICAL);
        const int margin = FromDIP(12);
        auto* value = new wxStaticText(&dialog, wxID_ANY, "");
        auto* slider = new wxSlider(&dialog, wxID_ANY, inputGainDb_, Receiver::minInputGainDb,
                                    Receiver::maxInputGainDb, wxDefaultPosition, FromDIP(wxSize(280, -1)));
        auto* hint = new wxStaticText(&dialog, wxID_ANY, _("To prevent source clipping, lower the gain at the source."));
        hint->Wrap(FromDIP(280));
        layout->Add(value, 0, wxALL, margin);
        layout->Add(slider, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, margin);
        layout->Add(hint, 0, wxLEFT | wxRIGHT | wxBOTTOM, margin);
        auto* buttons = new wxBoxSizer(wxHORIZONTAL);
        auto* reset = new wxButton(&dialog, wxID_ANY, _("Reset"));
        auto* done = new wxButton(&dialog, wxID_OK, _("Done"));
        buttons->Add(reset, 0, wxRIGHT, margin);
        buttons->Add(done);
        layout->Add(buttons, 0, wxALIGN_RIGHT | wxLEFT | wxRIGHT | wxBOTTOM, margin);
        dialog.SetEscapeId(wxID_OK);

        const int previous = inputGainDb_;
        const auto apply = [&] {
            inputGainDb_ = slider->GetValue();
            receiver_.setInputGainDb(inputGainDb_);
            value->SetLabel(wxString::Format(_("Digital gain  %+d dB"), inputGainDb_));
        };
        slider->Bind(wxEVT_SLIDER, [&](wxCommandEvent&) { apply(); });
        reset->Bind(wxEVT_BUTTON, [&](wxCommandEvent&) {
            slider->SetValue(0);
            apply();
        });
        apply();
        dialog.SetSizerAndFit(layout);
        const auto anchor = inputMeter_->ClientToScreen(wxPoint(inputMeter_->GetClientSize().x, 0));
        const auto size = dialog.GetSize();
        dialog.Move(anchor - wxPoint(size.x, size.y + margin));
        slider->SetFocus();
        dialog.ShowModal();
        if (inputGainDb_ != previous) {
            config_->Write("/Receiver/InputGainDb", static_cast<long>(inputGainDb_));
            if (!config_->Flush()) {
                message_ = _("Could not save input gain.");
                status();
            }
        }
    }

    void stop() {
        connectingTci_.reset();
        receiver_.stop();
        resetTciSpotConnection();
        inputMeter_->update({}, false);
    }

    void resetTciSpotConnection() {
        spotTci_.reset();
        nextTciSpotConnect_ = {};
        tciSpotError_.clear();
    }

    void serviceTciSpotConnection(std::chrono::steady_clock::time_point now) {
        const auto& spots = settings_.network;
        if (!spots.tciSpots || spots.reuseTciForSpots || !receiver_.running()) {
            if (spotTci_ || !tciSpotError_.empty()) {
                resetTciSpotConnection();
                status();
            }
            return;
        }
        try {
            if (!spotTci_ && now >= nextTciSpotConnect_)
                spotTci_ = std::make_unique<TciSpotClient>(spots.tciSpotEndpoint);
            if (spotTci_) {
                spotTci_->service();
                if (spotTci_->ready() && !tciSpotError_.empty()) {
                    tciSpotError_.clear();
                    status();
                }
            }
        } catch (const std::exception& error) {
            spotTci_.reset();
            nextTciSpotConnect_ = now + std::chrono::seconds(5);
            auto reason = exceptionMessage(error);
            reason.Replace("\n", " ");
            const auto notice = wxString::Format(_("TCI spots: %s"), reason);
            if (notice != tciSpotError_) {
                tciSpotError_ = notice;
                status();
            }
        }
    }

    void status() {
        updateQsyControls();
        const wxString state = connectingTci_ ? _("Connecting to TCI…") :
                               receiver_.running() ? (blind_ ? _("Blind mode") : _("Receiving")) : _("Receiver stopped");
        SetStatusText(state, 0);
        SetStatusText(wxString::Format(_("Decoders %zu / %d"), channels_.size(), decoderLimit(settings_.misc)), 1);
        const bool console = settings_.mode == ReceiverMode::SdrConsole;
        const bool tciMode = isTciMode(settings_.mode);
        wxString radio = radioName(settings_.radio.backend);
        if (console) radio = "SDRConsole V3";
        else if (tciMode) radio = settings_.mode == ReceiverMode::TciAf ? _("TCI AF") : _("TCI IQ");
#ifdef _WIN32
        if (usingN1mm() && !catDial_) radio = n1mmError_.empty() ? _("Waiting for N1MM Radio broadcasts") : n1mmError_;
#endif
        SetStatusText(!tciSpotError_.empty() ? tciSpotError_ : (message_.empty() ? radio : message_), 2);
        SetStatusText(network_.listening() ? wxString::Format(_("Telnet users %zu"), network_.users()) : "", 3);
        if (auto* bar = GetMenuBar()) {
            for (const auto& item : {std::pair{Capture, capturing()}, std::pair{Scope, visible(scope_)},
                                     std::pair{Calls, visible(calls_)}, std::pair{Blind, blind_},
                                     std::pair{Bandmap, showBandmap_}, std::pair{Spectrogram, showSpectrogram_},
                                     std::pair{TranscriptView, showTranscript_}, std::pair{ToggleToolbar, toolbar_->IsShown()},
                                     std::pair{AlwaysOnTop, onTop_}})
                bar->Check(item.first, item.second);
            if (auto* item = bar->FindItem(ToggleMenuBar)) item->Check(true);
            bar->Enable(TranscriptView, showBandmap_ || showSpectrogram_);
            bar->Check(LanguageSystem, settings_.misc.language == "system");
            bar->Check(LanguageEnglish, settings_.misc.language == "en");
            bar->Check(LanguageChinese, settings_.misc.language == "zh_CN");
        }
        toolbar_->ToggleTool(Capture, capturing());
        toolbar_->ToggleTool(Scope, visible(scope_));
        toolbar_->ToggleTool(Calls, visible(calls_));
        toolbar_->ToggleTool(Blind, blind_);
        if (shownRunning_ != capturing()) {
            shownRunning_ = capturing();
            toolbar_->SetToolNormalBitmap(Capture, shownRunning_ ? stopIcon_ : startIcon_);
        }
        const auto* tci = receiver_.tci();
        const bool showCenter = console && settings_.radio.backend == RadioBackend::None;
        const auto frequency = showCenter ? rfOrigin() : dialFrequency();
        dialButton_->SetLabel(frequency ? wxString::Format(_("%.3f kHz"), frequency / 1000.0)
                                        : wxString(showCenter ? _("Center frequency") : _("Read dial")));
        const bool canRead = tciMode ? tci != nullptr : !showCenter && !pending_.valid();
        const bool canTune = canRead && (tciMode || !radioReadOnly(settings_.radio.backend));
        dialButton_->Enable(canRead);
        toolbar_->EnableTool(Tune, canTune);
        if (auto* bar = GetMenuBar()) bar->Enable(Tune, canTune);
    }

    static bool visible(wxWindow* window) { return window && window->IsShown(); }

    void createToolbar() {
        toolbar_ = CreateToolBar(wxTB_HORIZONTAL | wxTB_FLAT | wxTB_TEXT);
        toolbar_->SetToolBitmapSize(wxSize(22, 22));
        startIcon_ = toolBitmap(Capture);
        stopIcon_ = toolBitmap(Capture, true);
        for (const auto& tool : tools) {
            const auto image = tool.action == Capture ? startIcon_ : toolBitmap(tool.action);
            if (tool.action == Capture || tool.action == Scope || tool.action == Calls || tool.action == Blind)
                toolbar_->AddCheckTool(tool.action, wxGetTranslation(wxString::FromUTF8(tool.label)), image, wxNullBitmap);
            else
                toolbar_->AddTool(tool.action, wxGetTranslation(wxString::FromUTF8(tool.label)), image);
        }
        toolbar_->AddStretchableSpace();
        dialButton_ = new wxButton(toolbar_, ReadDial, _("Read dial"), wxDefaultPosition, wxSize(116, -1));
        toolbar_->AddControl(dialButton_);
        dialButton_->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { perform(ReadDial); });
        toolbar_->Realize();
#ifdef _WIN32
        wxIcon icon("MORSESKIMMER", wxBITMAP_TYPE_ICO_RESOURCE);
        if (icon.IsOk()) SetIcon(icon);
#endif
    }

    void createBandmapToolbar(wxPanel* body, wxBoxSizer* layout) {
        auto* row = new wxBoxSizer(wxHORIZONTAL);
        waterfallHeading_ = new wxStaticText(body, wxID_ANY, "");
        waterfallHeading_->SetToolTip(_("Shows whether the waterfall's frequency ruler displays audio pitch or receiver offset."));
        row->Add(waterfallHeading_, 1, wxALIGN_CENTER_VERTICAL | wxLEFT, 10);
        bandmapHeading_ = new wxPanel(body);
        auto* group = new wxBoxSizer(wxHORIZONTAL);
        auto* title = new wxStaticText(bandmapHeading_, wxID_ANY, _("Bandmap"));
        title->SetToolTip(_("Decoded callsign labels are aligned to their signal frequencies."));
        group->Add(title, 0, wxALIGN_CENTER_VERTICAL | wxLEFT | wxRIGHT, 6);
        auto* toolbar = new wxToolBar(bandmapHeading_, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                                      wxTB_HORIZONTAL | wxTB_FLAT | wxTB_NODIVIDER | wxTB_NOALIGN);
        toolbar->SetToolBitmapSize(FromDIP(wxSize(22, 22)));
        toolbar->AddCheckTool(FilterLabels, _("Filter Labels"), toolBitmap(FilterLabels), wxNullBitmap);
        toolbar->AddTool(LabelMenu, _("Label Options"), toolBitmap(LabelMenu));
        toolbar->AddSeparator();
        toolbar->AddTool(DeleteLabels, _("Delete All Labels"), toolBitmap(DeleteLabels));
        toolbar->Realize();
        toolbar->ToggleTool(FilterLabels, filteringLabels_);
        toolbar->Bind(wxEVT_TOOL, [this](wxCommandEvent& event) {
            filteringLabels_ = event.IsChecked();
            chart_->refreshOverlay();
        }, FilterLabels);
        toolbar->Bind(wxEVT_TOOL, [this, toolbar](wxCommandEvent&) { showLabelMenu(*toolbar); }, LabelMenu);
        toolbar->Bind(wxEVT_TOOL, [this](wxCommandEvent&) { perform(DeleteLabels); }, DeleteLabels);
        group->Add(toolbar, 0, wxALIGN_CENTER_VERTICAL);
        bandmapHeading_->SetSizer(group);
        bandmapMinWidth_ = std::max(155, group->GetMinSize().x);
        row->Add(bandmapHeading_, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 10);
        layout->Add(row, 0, wxEXPAND | wxTOP | wxBOTTOM, 2);
    }

    BandmapLabelOptions labelOptions() const {
        auto plan = settings_.misc;
        plan.cwOnly = true;
        // Mark the CW segment on the scale only when the RF frequency is known.
        const auto origin = rfOrigin();
        return {filteringLabels_ ? labelMode_ : BandmapLabelMode::RawText, showReports_,
                origin ? cwDecodeRange(filterBand(settings_, receiverCoverage()), origin, rfDirection(), plan)
                       : Receiver::DecodeRange{},
                settings_.misc.cwOnly ? decoderRange() : Receiver::DecodeRange{}, pinnedOffset()};
    }

    void showLabelMenu(wxToolBar& toolbar) {
        wxMenu menu;
        menu.AppendRadioItem(VerifiedLabels, _("Verified Calls"), _("Show calls that meet the selected validation level."));
        menu.AppendRadioItem(AllLabels, _("All Calls"), _("Show up to three recent distinct calls for each signal."));
        menu.AppendRadioItem(RawLabels, _("Raw Text"), _("Show recent decoded text without callsign filtering."));
        menu.Check(VerifiedLabels + static_cast<int>(labelMode_), true);
        menu.AppendSeparator();
        menu.AppendCheckItem(Show599, _("Show 599"), _("Show a report badge when a signal decodes 599."));
        menu.Check(Show599, showReports_);
        menu.Bind(wxEVT_MENU, [this, &toolbar](wxCommandEvent& event) {
            if (event.GetId() == Show599) showReports_ = event.IsChecked();
            else {
                labelMode_ = static_cast<BandmapLabelMode>(event.GetId() - VerifiedLabels);
                filteringLabels_ = true;
                toolbar.ToggleTool(FilterLabels, true);
            }
            chart_->refreshOverlay();
        });
        toolbar.PopupMenu(&menu, FromDIP(28), toolbar.GetClientSize().y);
    }

    std::int64_t waterfallCenterHz() const {
        return isAudioMode(settings_.mode) ? 0 : rfOrigin();
    }

    ReceiverBand receiverCoverage() const {
        if (receiver_.running()) return receiver_.band();
        const int rate = settings_.mode == ReceiverMode::TciIq ? settings_.tci.iqSampleRate :
                         settings_.mode == ReceiverMode::SdrConsole ? defaultAudioSampleRate : settings_.sampleRate;
        return receiverBand(settings_.mode, rate);
    }

    std::optional<int> followedVfoOffset() const {
        return followVfo_ ? pinnedOffset() : std::nullopt;
    }

    void updatePaneVisibility() {
        const bool showChart = showBandmap_ || showSpectrogram_;
        if (!showChart) showTranscript_ = true;
        auto* body = chart_->GetParent();
        auto* layout = body->GetSizer();
        waterfallHeading_->Show(showSpectrogram_);
        bandmapHeading_->Show(showBandmap_);
        layout->Show(chart_, showChart);
        layout->GetItem(transcriptPane_)->SetProportion(showChart ? 0 : 1);
        layout->Show(transcriptPane_, showTranscript_);
        // Freeze while the layout changes, then thaw and refresh once.
        // Update() was tried before and made it worse: forcing a paint
        // in the middle of a drag leaves a trail at every intermediate
        // position, so do not force one here.
        body->Freeze();
        body->Layout();
        body->Thaw();
        body->Refresh();
        updateHeightLimit();
    }

    void updateView(int width, int height) {
        const auto band = receiverCoverage();
        if (band != waterfallBand_) {
            waterfallBand_ = band;
            viewInitialized_ = false;
        }
        plot_.right = width - 10;
        const auto bandmapWidth = std::clamp(width / 4, bandmapMinWidth_, std::max(318, bandmapMinWidth_));
        if (showBandmap_ && bandmapHeading_->GetMinSize().x != bandmapWidth) {
            bandmapHeading_->SetMinSize(wxSize(bandmapWidth, -1));
            bandmapHeading_->GetParent()->Layout();
        }
        plot_.rfCenterHz = waterfallCenterHz();
        wxString title;
        if (isAudioMode(settings_.mode)) {
            const auto passband = filterBand(settings_);
            title = wxString::Format(_("Waterfall  |  Audio Hz  |  BW %d Hz"), passband.high - passband.low);
        } else {
            title = plot_.rfCenterHz ? _("Waterfall  |  Radio KHz") : _("Waterfall  |  Offset Hz");
            title += wxString::Format(_("  |  BW %gKHz"), (band.high - band.low) / 1000.0);
            if (settings_.misc.cwOnly) {
                const auto range = decoderRange();
                const int cwBandwidth = range ? range->second - range->first : 0;
                title += wxString::Format(_(" (CW %gKHz)"), cwBandwidth / 1000.0);
            }
        }
        if (waterfallHeading_->GetLabel() != title) waterfallHeading_->SetLabel(title);
        const int rulerWidth = plot_.rfCenterHz ? 80 : 60;
        plot_.scaleRight = showSpectrogram_ ? plot_.right - (showBandmap_ ? bandmapWidth : 0)
                                           : plot_.left + rulerWidth;
        plot_.waterfallRight = plot_.scaleRight - rulerWidth;
        auto& frequency = plot_.frequency;
        const int centerHz = frequency.hzAt((frequency.top + frequency.bottom - 1) / 2);
        const bool scaleChanged = frequency.hzPerPixel != waterfallHzPerPixel_;
        frequency.top = waterfallTopInset;
        frequency.bottom = std::max(waterfallTopInset, height - waterfallBottomInset);
        frequency.hzPerPixel = waterfallHzPerPixel_;
        const int span = std::max(0, frequency.bottom - frequency.top - 1) * frequency.hzPerPixel;
        if (!viewInitialized_) {
            if (isAudioMode(settings_.mode) && settings_.filterBandwidth > 0)
                frequency.bottomHz = settings_.pitch - span / 2;
            else
                frequency.bottomHz = isAudioMode(settings_.mode) ? band.low : -span / 2;
            viewInitialized_ = true;
        } else if (scaleChanged) {
            frequency.bottomHz = centerHz - span / 2;
        }
        viewedVfoOffset_ = followedVfoOffset();
        frequency.fitToBand(band, viewedVfoOffset_);
        const auto passband = filterBand(settings_, band);
        if (plot_.waterfallRight > plot_.left && frequency.bottom > frequency.top) {
            const double halfPixel = frequency.hzPerPixel / 2.0;
            const WaterfallRange range{std::max<double>(passband.low, frequency.bottomHz - halfPixel),
                                       std::min<double>(passband.high, frequency.hzAt(frequency.top) + halfPixel)};
            receiver_.setWaterfallRange(range);
            display_.setRange(range, plot_.rfCenterHz);
        } else {
            receiver_.setWaterfallRange({0, 0});
        }
        chart_->setView(plot_, passband);
        if (followVfo_ && visible(scope_)) scopeChart_->Refresh(false);
        if (!heightLimitPending_) {
            heightLimitPending_ = true;
            CallAfter([this] {
                heightLimitPending_ = false;
                updateHeightLimit();
            });
        }
    }

    void syncWaterfallView() {
        if (plot_.rfCenterHz == waterfallCenterHz() && !(receiverCoverage() != waterfallBand_) &&
            viewedVfoOffset_ == followedVfoOffset()) return;
        const auto size = chart_->GetClientSize();
        updateView(size.x, size.y);
        if (visible(scope_)) scopeChart_->Refresh(false);
    }

    void updateHeightLimit(bool keepWaterfallFull = false) {
        if (IsIconized()) return;
        auto size = GetSize();
        const int chromeHeight = size.y - GetClientSize().y;
        // The window minimum is always based on the waterfall's base
        // minimum height (36 DIP), even when the waterfall is currently
        // pinned at its full height below, so the window can still be
        // dragged back down to its small size.
        const int chartBaseMin = FromDIP(36);
        const int chartCurrentMin = chart_->IsShown() ? chart_->GetMinSize().y : chartBaseMin;
        const int minHeight = chromeHeight + chart_->GetContainingSizer()->CalcMin().y -
                              std::max(0, chartCurrentMin - chartBaseMin);
        // Waterfall height stays locked: chartLimit is the height needed to
        // show the whole band. The window itself is no longer capped. When
        // the window grows taller than the height needed for a full
        // waterfall, the chart is pinned at chartLimit and the transcript
        // takes all the extra height.
        int chartLimit = wxDefaultCoord;
        const bool bandwidthKnown = settings_.mode != ReceiverMode::SdrConsole ||
                                    (receiver_.running() && consoleSpectrum_.sampleRate > 0);
        if (chart_->IsShown() && bandwidthKnown) {
            const int bandwidth = waterfallBand_.high - waterfallBand_.low;
            const int rows = (bandwidth + waterfallHzPerPixel_ - 1) / waterfallHzPerPixel_ + 1;
            chartLimit = waterfallTopInset + rows + waterfallBottomInset;
        }
        if (GetMaxSize().y != wxDefaultCoord || GetMinSize().y != minHeight)
            SetSizeHints(mainWindowMinWidth, minHeight, wxDefaultCoord, wxDefaultCoord);
        bool changed = false;
        if (chart_->IsShown() && chartLimit != wxDefaultCoord) {
            auto* layout = chart_->GetContainingSizer();
            const int fullHeight = minHeight + std::max(0, chartLimit - chartBaseMin);
            // A font-size change must not shrink the waterfall: if it was
            // pinned at its full height, grow the window instead so the
            // taller transcript fits under a full waterfall.
            const bool wasTall = chartCurrentMin == chartLimit;
            if (keepWaterfallFull && wasTall && size.y < fullHeight) {
                SetSize(GetSize().x, fullHeight);
                size.y = fullHeight;
            }
            const bool tall = size.y >= fullHeight;
            if (tall) {
                if (chartCurrentMin != chartLimit) {
                    chart_->SetMinSize(wxSize(wxDefaultCoord, chartLimit));
                    changed = true;
                }
                if (layout->GetItem(chart_)->GetProportion() != 0) {
                    layout->GetItem(chart_)->SetProportion(0);
                    changed = true;
                }
                if (layout->GetItem(transcriptPane_)->GetProportion() != 1) {
                    layout->GetItem(transcriptPane_)->SetProportion(1);
                    changed = true;
                }
            } else {
                if (chartCurrentMin != chartBaseMin) {
                    chart_->SetMinSize(wxSize(wxDefaultCoord, chartBaseMin));
                    changed = true;
                }
                if (layout->GetItem(chart_)->GetProportion() != 1) {
                    layout->GetItem(chart_)->SetProportion(1);
                    changed = true;
                }
                if (layout->GetItem(transcriptPane_)->GetProportion() != 0) {
                    layout->GetItem(transcriptPane_)->SetProportion(0);
                    changed = true;
                }
            }
        }
        if (size.y < minHeight) {
            if (IsMaximized()) Maximize(false);
            SetSize(GetSize().x, minHeight);
        } else if (changed) {
            // On Windows, Layout() alone leaves a ghost behind when the
            // proportions flip: the chart jumps to its full height and the
            // transcript header moves down in one step, but the old header
            // pixels at the old position are not erased. Freeze the panel
            // while the layout changes, then thaw and refresh once, so the
            // move is painted as one step. Do not call Update() here: it
            // was tried before and forced a paint at every intermediate
            // position during a drag, which made the trail much worse.
            auto* parent = chart_->GetParent();
            parent->Freeze();
            parent->Layout();
            parent->Thaw();
            parent->Refresh();
        }
    }

    void pan(int pixels) {
        plot_.frequency.bottomHz += pixels * plot_.frequency.hzPerPixel;
        updateView(chart_->GetClientSize().x, chart_->GetClientSize().y);
        chart_->Refresh(false);
    }

    void startPan(const wxMouseEvent& event) {
        if (dragY_) return;
        dragButton_ = event.GetButton();
        dragY_ = event.GetY();
        chart_->CaptureMouse();
    }

    void clickChart(wxMouseEvent& e) {
        if (dragY_) return;
        if (wxWindow::FindFocus() == transcriptText_) chart_->SetFocus();
        const auto y = e.GetY();
        const auto x = e.GetX();
        auto& frequency = plot_.frequency;
        if (y < frequency.top || y >= frequency.bottom || x < 0 || x >= plot_.right) return;
        if (e.ShiftDown() && x >= plot_.left && x < plot_.scaleRight) {
            const int hz = frequency.hzAt(y);
            if (hz >= waterfallBand_.low && hz < waterfallBand_.high) pinFrequency(hz);
            return;
        }
        if (x < plot_.left) {
            const int lastRow = frequency.bottom - 1;
            const int rows = lastRow - frequency.top;
            const int bandwidth = waterfallBand_.high - waterfallBand_.low;
            const int visibleSpan = rows * frequency.hzPerPixel;
            if (rows > 0 && visibleSpan < bandwidth) {
                const double position = (y - frequency.top) / static_cast<double>(rows);
                const int targetHz = waterfallBand_.high - static_cast<int>(std::lround(bandwidth * position));
                frequency.bottomHz = targetHz - visibleSpan / 2;
                const auto size = chart_->GetClientSize();
                updateView(size.x, size.y);
            }
            return;
        }
        if (x >= plot_.waterfallRight && x < plot_.scaleRight) {
            startPan(e);
            return;
        }
        if (x >= plot_.labelLeft() && x < plot_.labelRight()) {
            const auto labels = placeBandmapLabels(plot_, channels_, liveId(), labelOptions());
            const auto label = std::find_if(labels.begin(), labels.end(),
                                            [y](const auto& row) { return std::abs(row.labelY - y) <= 7; });
            if (label != labels.end()) {
                const auto id = channels_[label->channelIndex].id;
                selectSnappedChannel(id);
                return;
            }
        }
        int distance = 9;
        std::uint64_t chosen = 0;
        for (const auto& channel : channels_) {
            const auto row = plot_.frequency.yAt(channel.hz);
            const auto delta = std::abs(row - y);
            if (row < plot_.frequency.top || row >= plot_.frequency.bottom || delta >= distance) continue;
            chosen = channel.id;
            distance = delta;
        }
        selectSnappedChannel(chosen);
    }

    void selectSnappedChannel(std::uint64_t id) {
        if (id) select(!frequencyPin_ && id == liveId() ? 0 : id);
    }

    std::uint64_t liveId() const {
        if (frequencyPin_) return frequencyPin_->decoderId;
        return transcript_ && transcriptLive_ ? transcript_->id : 0;
    }

    std::optional<int> pinnedOffset() const {
        if (!frequencyPin_) return {};
        const auto& pin = *frequencyPin_;
        const auto origin = rfOrigin();
        if (pin.rfHz && !origin) return {};
        if (!pin.rfHz && pin.mode != settings_.mode) return {};
        const auto hz = pin.rfHz ? (pin.rfHz - origin) * rfDirection() : pin.offset;
        const auto band = receiverCoverage();
        if (hz < band.low || hz >= band.high) return {};
        return static_cast<int>(hz);
    }

    void pinFrequency(int hz) {
        const auto origin = rfOrigin();
        pinFrequency(hz, origin ? origin + rfDirection() * hz : 0);
    }

    void pinFrequency(int hz, std::int64_t rfHz, const Channel* selected = nullptr) {
        const bool wasLive = transcriptLive_;
        const auto snapshot = selected ? std::optional<Channel>(*selected) : std::nullopt;
        if (followVfo_) setVfoFollow(false);
        clearFrequencyPin();
        frequencyPin_.emplace(hz, settings_.mode, rfHz, receiver_.decoderGeneration());
        auto& pin = *frequencyPin_;
        if (snapshot) {
            pin.history = std::move(transcriptHistory_);
            pin.current = *snapshot;
            if (wasLive) pin.decoderId = receiver_.pinDecoder(hz);
            if (pin.decoderId != snapshot->id) pin.finishSegment();
            if (!wasLive) pin.seen.clear();
        }
        transcriptHistory_ = {};
        selectedTranscriptGeneration_.reset();
        syncFrequencyPin();
        updateTranscript(true);
        chart_->refreshOverlay();
        if (visible(scope_)) scopeChart_->Refresh(false);
    }

    void clearFrequencyPin() {
        if (!frequencyPin_) return;
        receiver_.unpinDecoder();
        auto& pin = *frequencyPin_;
        pin.finishSegment();
        pin.history.hz = pin.offset;
        transcriptRfHz_ = pin.rfHz;
        transcript_ = std::move(pin.history);
        transcriptLive_ = false;
        frequencyPin_.reset();
        updateTranscript(true);
        chart_->refreshOverlay();
        if (visible(scope_)) scopeChart_->Refresh(false);
    }

    void syncFrequencyPin() {
        auto& pin = *frequencyPin_;
        const auto generation = receiver_.decoderGeneration();
        if (pin.generation != generation) {
            pin.finishSegment();
            pin.seen.clear();
            pin.decoderId = 0;
            pin.generation = generation;
        }
        if (!pin.rfHz && pin.mode == settings_.mode) {
            const auto origin = rfOrigin();
            if (origin) pin.rfHz = origin + rfDirection() * pin.offset;
        }
        pin.status = _("Waiting for signal");
        const auto anchor = pinnedOffset();
        const auto range = decoderRange();
        if (!receiver_.running() || blind_) return;
        if (followVfo_ && !rfOrigin()) {
            pin.status = _("Waiting for RF reference");
            return;
        }
        if (!anchor || !range || *anchor < range->first || *anchor >= range->second) {
            receiver_.unpinDecoder();
            pin.finishSegment();
            pin.decoderId = 0;
            pin.status = _("Outside decoding range");
            return;
        }
        if (followVfo_) pin.offset = *anchor;
        const auto nearby = [&](const Channel& channel) {
            return std::abs(channel.hz - *anchor) <= transcriptPinToleranceHz;
        };
        const auto active = [](const Channel& channel) {
            return channel.state == MORSEDEC_STATE_DECODING || channel.state == MORSEDEC_STATE_LOCKED_DECODING;
        };
        const Channel* current = nullptr;
        const Channel* candidate = nullptr;
        bool ambiguous = false;
        for (const auto& channel : channels_) {
            if (channel.id == pin.decoderId) current = &channel;
            if (nearby(channel) && active(channel)) {
                ambiguous |= candidate != nullptr;
                candidate = &channel;
            }
        }
        if (current && !nearby(*current)) {
            receiver_.unpinDecoder();
            pin.finishSegment();
            pin.decoderId = 0;
            current = nullptr;
        }
        if (current && (!pin.current || !current->text.empty())) pin.current = *current;
        if (current && active(*current)) {
            pin.status = _("Decoding");
            return;
        }
        if (ambiguous) {
            pin.status = _("Multiple nearby signals");
            return;
        }
        if (candidate) {
            if (const auto id = receiver_.pinDecoder(candidate->hz)) {
                if (id != pin.decoderId) pin.finishSegment();
                pin.decoderId = id;
                if (id == candidate->id) {
                    pin.current = *candidate;
                    pin.status = _("Decoding");
                }
            }
        } else if (!current) {
            // The cached channel list can lag immediately after creating a native pin.
            const auto id = receiver_.pinDecoder(*anchor);
            if (id && id != pin.decoderId) {
                pin.finishSegment();
                pin.decoderId = id;
            }
        }
    }

    void setVfoFollow(bool enabled) {
        followVfo_ = enabled;
        followVfoButton_->SetValue(enabled);
        if (enabled) {
            clearFrequencyPin();
            transcript_.reset();
            transcriptLive_ = false;
            transcriptHistory_ = {};
            selectedTranscriptGeneration_.reset();
            nextDialRead_ = {};
            if (updateVfoTarget() && frequencyPin_) syncFrequencyPin();
        } else {
            clearFrequencyPin();
        }
        updateTranscript(true);
        chart_->refreshOverlay();
        if (visible(scope_)) scopeChart_->Refresh(false);
    }

    bool updateVfoTarget() {
        if (!followVfo_) return false;
        const auto dial = receiver_.running() && (isTciMode(settings_.mode) || !dialReadFailed_)
                        ? dialFrequency() : 0;
        const auto previous = frequencyPin_ ? frequencyPin_->rfHz : 0;
        if (dial == previous) return false;
        receiver_.unpinDecoder();
        frequencyPin_.reset();
        transcript_.reset();
        transcriptLive_ = false;
        if (dial > 0) frequencyPin_.emplace(0, settings_.mode, dial, receiver_.decoderGeneration());
        return true;
    }

    void updateTranscript(bool force = false) {
        if (!frequencyPin_ && transcript_ && transcriptLive_) {
            const auto origin = rfOrigin();
            transcriptRfHz_ = origin ? origin + rfDirection() * transcript_->hz : 0;
        }
        const auto rfHz = frequencyPin_ ? frequencyPin_->rfHz : transcript_ ? transcriptRfHz_ : 0;
        const auto pinLabel = frequencyPin_ && !followVfo_ ? _("Unpin frequency") : _("Pin frequency");
        if (pinLabel != pinButton_->GetLabel()) pinButton_->SetLabel(pinLabel);
        pinButton_->Enable(!followVfo_ && (frequencyPin_ || transcript_));
        transcriptQsyButton_->Enable(canQsy(transcriptFrequency()));
        const wxString missing = wxS("—");
        auto frequency = missing;
        auto state = followVfo_ ? _("Waiting for VFO") : _("No signal selected");
        std::wstring_view latestCall;
        int wpm = 0;
        if (frequencyPin_) {
            frequency = wxString::Format(_("%d Hz"), frequencyPin_->offset);
            state = frequencyPin_->status;
            latestCall = frequencyPin_->history.latestConfidentCall;
            if (frequencyPin_->current) {
                wpm = frequencyPin_->current->wpm;
                if (!frequencyPin_->current->latestConfidentCall.empty())
                    latestCall = frequencyPin_->current->latestConfidentCall;
            }
        } else if (transcript_) {
            frequency = wxString::Format(_("%d Hz"), transcript_->hz);
            wpm = transcript_->wpm;
            latestCall = transcript_->latestConfidentCall;
            if (latestCall.empty()) latestCall = transcriptHistory_.latestConfidentCall;
            state = transcriptLive_ ? wxGetTranslation(wxString::FromUTF8(channelStateName(transcript_->state)))
                                    : _("Signal ended");
        }
        if (rfHz) frequency = wxString::Format(_("%.3f kHz"), rfHz / 1000.0);
        const auto speed = wpm > 0 ? wxString::Format(_("%d WPM"), wpm) : missing;
        const auto call = latestCall.empty() ? missing : wxString(latestCall.data(), latestCall.size());
        const auto details = wxString::Format(_("Frequency: %s  |  CALL: %s  |  Speed: %s  |  Status: %s"),
                                              frequency, call, speed, state);
        if (details != transcriptDetails_->GetLabel()) {
            transcriptDetails_->SetLabel(details);
            transcriptDetails_->SetToolTip(details);
        }
        if (!force && wxWindow::FindFocus() == transcriptText_) return;
        Channel output{};
        const Channel* shown = &output;
        if (frequencyPin_) {
            output = frequencyPin_->history;
            frequencyPin_->appendCurrent(output);
        } else if (transcript_) {
            if (transcriptHistory_.text.empty()) {
                shown = &*transcript_;
            } else {
                output = transcriptHistory_;
                appendTranscriptSegment(output, *transcript_);
            }
        }
        refreshTranscriptText(*transcriptText_, wxString(shown->text), shown->callsignSpans, transcriptSpans_);
    }

    void select(std::uint64_t id, bool reveal = false) {
        if ((frequencyPin_ || followVfo_) && id) return;
        clearFrequencyPin();
        if (!id) {
            transcript_.reset();
            transcriptLive_ = false;
            selectedTranscriptGeneration_.reset();
        } else {
            const auto channel = std::find_if(channels_.begin(), channels_.end(),
                                              [id](const Channel& item) { return item.id == id; });
            if (channel == channels_.end()) return;
            transcript_ = *channel;
            transcriptLive_ = true;
            selectedTranscriptGeneration_ = receiver_.decoderGeneration();
            if (!channel->callsigns.empty() && rfOrigin()) {
                const auto first = channel->callsigns.substr(0, channel->callsigns.find(L' '));
                network_.announceSelection(std::string(first.begin(), first.end()),
                                           rfOrigin() + rfDirection() * channel->hz);
            }
        }
        transcriptHistory_ = {};
        updateQsyControls();
        updateTranscript(true);
        if (transcript_ && reveal) {
            if (!showTranscript_) {
                showTranscript_ = true;
                updatePaneVisibility();
                status();
            }
            const auto y = plot_.frequency.yAt(transcript_->hz);
            if (y < plot_.frequency.top || y >= plot_.frequency.bottom)
                pan(plot_.frequency.bottom - 1 - (plot_.frequency.bottom - plot_.frequency.top) / 2 -
                    plot_.frequency.yAt(transcript_->hz));
        }
        chart_->refreshOverlay();
        if (visible(scope_)) scopeChart_->Refresh(false);
    }

    void updateChannels(std::vector<Channel> next) {
        const auto origin = rfOrigin();
        const auto direction = rfDirection();
        const auto generation = receiver_.decoderGeneration();
        if (callsGeneration_ != generation) {
            callsGeneration_ = generation;
            callsSeen_.clear();
        }
        std::map<std::uint64_t, std::map<std::string, std::uint64_t>> nextSeen;
        const auto now = std::chrono::steady_clock::now();
        const auto& spots = settings_.network;
        auto* receiverTci = spots.tciSpots && spots.reuseTciForSpots ? receiver_.tci() : nullptr;
        bool callsChanged = false;
        for (auto& channel : next) {
            auto previous = callsSeen_.extract(channel.id);
            if (!previous.empty()) nextSeen.insert(std::move(previous));
            channel.verifiedCalls.clear();
            channel.callsigns.clear();
            channel.latestConfidentCall.clear();
            channel.labelColor = 0x19363c;
            const auto hz = origin ? origin + direction * channel.hz : 0;
            std::uint64_t latestClearOrdinal = 0;
            for (auto entry = channel.decodedCalls.rbegin(); entry != channel.decodedCalls.rend(); ++entry) {
                const auto call = normalizeCall(std::string(entry->word.begin(), entry->word.end()));
                if (!acceptsCall(settings_.calls.level, call, entry->clearCopies, masterCalls_)) continue;
                if (channel.latestConfidentCall.empty() || entry->lastClearOrdinal > latestClearOrdinal) {
                    latestClearOrdinal = entry->lastClearOrdinal;
                    channel.latestConfidentCall = entry->word;
                }
                if (!channel.verifiedCalls.empty()) {
                    channel.verifiedCalls += L" ";
                    channel.callsigns += L" ";
                } else if (settings_.calls.loggerColors) {
                    const auto status = loggerStatuses_.find(call);
                    if (hz && status != loggerStatuses_.end() && std::abs(status->second.first - hz) <= 1000)
                        channel.labelColor = status->second.second;
                } else {
                    channel.labelColor = masterCalls_.count(call) ? 0x21672a :
                        (entry->clearCopies >= 2 ? 0x215785 : 0x13605b);
                }
                if (entry->cq) channel.verifiedCalls += L"CQ ";
                channel.verifiedCalls += entry->word;
                channel.callsigns += entry->word;
                network_.spot(call, hz, channel.snr, channel.wpm, entry->cq, entry->de);
                auto& seen = nextSeen[channel.id];
                const auto prior = seen.find(call);
                const bool newDecode = prior == seen.end() || entry->lastClearOrdinal > prior->second;
                if (newDecode) seen[call] = entry->lastClearOrdinal;
                if (spots.tciSpots && newDecode && (!spots.cqOnly || entry->cq)) {
                    if (receiverTci) receiverTci->sendSpot(call, hz, channel.snr, channel.wpm, entry->cq, entry->de);
                    else if (!spots.reuseTciForSpots && spotTci_)
                        spotTci_->sendSpot(call, hz, channel.snr, channel.wpm, entry->cq, entry->de);
                }
                callsChanged |= rememberCall(entry->word, channel, hz, generation, now, newDecode);
            }
        }
        callsSeen_ = std::move(nextSeen);
        const bool countChanged = channels_.size() != next.size();
        const bool overlayChanged = countChanged || !std::equal(next.begin(), next.end(), channels_.begin(),
            [options = labelOptions()](const Channel& a, const Channel& b) {
                return a.id == b.id && a.hz == b.hz && a.state == b.state &&
                       a.verifiedCalls == b.verifiedCalls && a.allCalls == b.allCalls && a.qrl == b.qrl &&
                       a.report == b.report && a.labelColor == b.labelColor &&
                       (options.mode != BandmapLabelMode::RawText ||
                        (a.text == b.text && a.callsignSpans == b.callsignSpans));
            });
        channels_ = std::move(next);
        const bool targetChanged = updateVfoTarget();
        if (frequencyPin_) {
            const auto previousId = frequencyPin_->decoderId;
            syncFrequencyPin();
            updateTranscript(targetChanged);
            if (previousId != frequencyPin_->decoderId) chart_->refreshOverlay();
        } else if (transcript_ && selectedTranscriptGeneration_) {
            const bool wasLive = transcriptLive_;
            const bool sameSession = *selectedTranscriptGeneration_ == generation;
            auto channel = channels_.end();
            if (sameSession && wasLive) {
                channel = std::find_if(channels_.begin(), channels_.end(), [this](const Channel& item) {
                    return item.id == transcript_->id;
                });
            }
            if (sameSession && channel == channels_.end() && (!transcriptRfHz_ || origin)) {
                const auto anchor = transcriptRfHz_ ? (transcriptRfHz_ - origin) * direction : transcript_->hz;
                const auto nearbyActive = [anchor](const Channel& item) {
                    return std::abs(item.hz - anchor) <= transcriptPinToleranceHz &&
                           (item.state == MORSEDEC_STATE_DECODING || item.state == MORSEDEC_STATE_LOCKED_DECODING);
                };
                const auto candidate = std::find_if(channels_.begin(), channels_.end(), nearbyActive);
                if (candidate != channels_.end() &&
                    std::none_of(std::next(candidate), channels_.end(), nearbyActive)) {
                    if (candidate->id != transcript_->id) {
                        appendTranscriptSegment(transcriptHistory_, *transcript_);
                        *transcript_ = *candidate;
                    }
                    channel = candidate;
                }
            }
            transcriptLive_ = channel != channels_.end();
            if (transcriptLive_) {
                if (!channel->text.empty()) *transcript_ = *channel;
                else {
                    transcript_->hz = channel->hz;
                    transcript_->state = channel->state;
                }
            }
            updateTranscript();
            if (wasLive != transcriptLive_) {
                chart_->refreshOverlay();
                if (visible(scope_)) scopeChart_->Refresh(false);
            }
        } else if (targetChanged) updateTranscript(true);
        if (callsChanged) updateCalls();
        if (countChanged) status();
        if (overlayChanged || targetChanged) chart_->refreshOverlay();
        if (targetChanged && visible(scope_)) scopeChart_->Refresh(false);
    }

    bool rememberCall(const std::wstring& call, const Channel& channel, std::int64_t hz, std::uint64_t generation,
                      std::chrono::steady_clock::time_point now, bool newDecode) {
        const auto row = std::find_if(callsPresence_.begin(), callsPresence_.end(), [&](const CallsignPresence& row) {
            if (row.call != call) return false;
            const bool sameChannel = row.generation == generation && row.channelId == channel.id;
            if (!newDecode && !sameChannel) return false;
            if (row.rfHz > 0 && hz > 0) return std::abs(row.rfHz - hz) <= callsignMatchToleranceHz;
            return sameChannel || (row.rfHz <= 0 && hz <= 0 && row.generation == generation &&
                                   std::abs(row.offset - channel.hz) <= callsignMatchToleranceHz);
        });
        if (row == callsPresence_.end()) {
            if (!newDecode) return false;
            callsPresence_.push_back({++nextCallId_, generation, channel.id, call, channel.hz, hz, channel.labelColor, now});
            return true;
        }
        if (newDecode) {
            row->lastHeard = now;
            row->generation = generation;
            row->channelId = channel.id;
        }
        const auto frequency = hz > 0 && (newDecode || row->rfHz <= 0) ? hz : row->rfHz;
        const auto offset = newDecode ? channel.hz : row->offset;
        const bool changed = row->offset != offset || row->rfHz != frequency || row->color != channel.labelColor;
        row->offset = offset;
        row->rfHz = frequency;
        row->color = channel.labelColor;
        return changed;
    }

    void expireCalls(std::chrono::steady_clock::time_point now) {
        const auto cutoff = now - std::chrono::seconds(settings_.calls.holdSeconds);
        const auto expired = std::remove_if(callsPresence_.begin(), callsPresence_.end(),
                                            [cutoff](const CallsignPresence& row) { return row.lastHeard <= cutoff; });
        if (expired == callsPresence_.end()) return;
        callsPresence_.erase(expired, callsPresence_.end());
        updateCalls();
    }

    void updateCalls() {
        if (!visible(calls_)) return;
        long selected = callsList_->GetNextItem(-1, wxLIST_NEXT_ALL, wxLIST_STATE_SELECTED);
        const auto id = selected >= 0 ? callsList_->GetItemData(selected) : 0;
        std::sort(callsPresence_.begin(), callsPresence_.end(), [](const auto& a, const auto& b) {
            return std::tie(a.rfHz, a.offset, a.call) < std::tie(b.rfHz, b.offset, b.call);
        });
        callsList_->Freeze();
        callsList_->DeleteAllItems();
        for (const auto& presence : callsPresence_) {
            const auto frequency = wxString::Format("%lld", static_cast<long long>(
                presence.rfHz > 0 ? presence.rfHz : presence.offset));
            const auto row = callsList_->InsertItem(callsList_->GetItemCount(), frequency);
            callsList_->SetItem(row, 1, wxString(presence.call));
            const auto color = wxColour(presence.color >> 16, (presence.color >> 8) & 255, presence.color & 255);
            callsList_->SetItemTextColour(row, color.ChangeLightness(wxSystemSettings::GetAppearance().IsDark() ? 165 : 100));
            callsList_->SetItemPtrData(row, static_cast<wxUIntPtr>(presence.id));
            if (id == presence.id) callsList_->SetItemState(row, wxLIST_STATE_SELECTED, wxLIST_STATE_SELECTED);
        }
        callsList_->Thaw();
        updateQsyControls();
    }

    std::optional<ReceiverBand> scopeViewport(ReceiverBand band) const {
        const auto& view = plot_.frequency;
        if (viewedVfoOffset_ && view.bottom - view.top > 1)
            return ReceiverBand{view.bottomHz, view.hzAt(view.top), band.tick};
        return {};
    }

    void toggleTool(int action) {
        auto*& window = action == Scope ? scope_ : calls_;
        if (!window) {
            const bool scope = action == Scope;
            window = new wxFrame(this, wxID_ANY, scope ? _("Band Scope") : _("Callsigns"), wxDefaultPosition,
                                 scope ? wxSize(630, 150) : wxSize(335, 380),
                                 wxCAPTION | wxCLOSE_BOX | wxFRAME_TOOL_WINDOW | wxRESIZE_BORDER);
            if (onTop_) setAlwaysOnTop(*window, true);
            window->SetToolTip(scope ? _("A compact view of signal power across the receiver's frequency range.")
                                     : _("Activate a row to select that signal and open its transcript."));
            setWindowTransitions(*window, settings_.misc.disableAnimation);
            if (scope) {
                window->SetMinClientSize(wxSize(FromDIP(150), FromDIP(48)));
                scopeChart_ = new Chart(window, [this](auto* cr, int w, int h, CanvasColors colors) {
                    const auto band = receiverCoverage();
                    paintBandScope(cr, w, h, band, filteredSpectrum(receiver_.spectrum()),
                                   frequencyPin_ ? pinnedOffset() : liveId() ? std::optional<int>(transcript_->hz) : std::nullopt,
                                   receiver_.running(),
                                   colors, scopeViewport(band));
                });
                scopeChart_->Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent& event) {
                    if (wxWindow::FindFocus() == transcriptText_) scopeChart_->SetFocus();
                    const auto band = receiverCoverage();
                    const auto size = scopeChart_->GetClientSize();
                    const auto viewport = scopeViewport(band);
                    if (event.ShiftDown()) {
                        if (const auto hz = bandScopeFrequencyAt(size.x, size.y, event.GetX(), event.GetY(),
                                                                band, viewport)) pinFrequency(*hz);
                    } else {
                        selectSnappedChannel(bandScopeChannelAt(size.x, size.y, event.GetX(), event.GetY(),
                                                                band, channels_, viewport));
                    }
                });
                scopeChart_->SetToolTip(_("Click near a signal to open its transcript, or Shift-click to pin a frequency."));
            } else {
                callsList_ = new wxListCtrl(window, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                                            wxLC_REPORT | wxLC_SINGLE_SEL);
                callsList_->SetToolTip(_("Activate a row to open its transcript while the signal is still being decoded."));
                callsList_->InsertColumn(0, _("Frequency (Hz)"), wxLIST_FORMAT_LEFT, 105);
                callsList_->InsertColumn(1, _("Callsigns"), wxLIST_FORMAT_LEFT, 205);
                callsList_->Bind(wxEVT_LIST_ITEM_ACTIVATED, [this](wxListEvent& e) {
                    const auto* presence = callPresenceAt(e.GetIndex());
                    if (presence && presence->generation == receiver_.decoderGeneration() &&
                        std::any_of(channels_.begin(), channels_.end(), [&](const Channel& channel) {
                            return channel.id == presence->channelId;
                        })) select(presence->channelId, true);
                });
                const auto selectionChanged = [this](wxListEvent& event) {
                    event.Skip();
                    updateQsyControls();
                };
                callsList_->Bind(wxEVT_LIST_ITEM_SELECTED, selectionChanged);
                callsList_->Bind(wxEVT_LIST_ITEM_DESELECTED, selectionChanged);
                callsQsyButton_ = new wxButton(window, wxID_ANY, _("QSY"));
                callsQsyButton_->SetToolTip(_("Tune the radio to the selected callsign's frequency."));
                callsQsyButton_->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { qsy(selectedCallFrequency(), calls_); });
                auto* layout = new wxBoxSizer(wxVERTICAL);
                layout->Add(callsList_, 1, wxEXPAND);
                layout->Add(callsQsyButton_, 0, wxALIGN_RIGHT | wxALL, 6);
                window->SetSizer(layout);
            }
            window->Bind(wxEVT_CLOSE_WINDOW, [this, window](wxCloseEvent& e) {
                if (!e.CanVeto()) { e.Skip(); return; }
                window->Hide();
                e.Veto();
                status();
            });
        }
        window->Show(!window->IsShown());
        if (window->IsShown() && action == Calls) updateCalls();
        status();
    }

    CallsDatabase readMasterCalls(const CallsSettings& calls) const {
        CallsDatabase result;
        const auto add = [&](const wxString& file) {
            const auto path = std::filesystem::u8path(file.ToStdString(wxConvUTF8));
            auto entries = loadMasterCalls(path);
            result.merge(entries);
        };
        const auto scpFile = superCheckPartialPath();
        if (wxFileName::FileExists(scpFile)) add(scpFile);
        if (!calls.masterFile.empty()) add(wxString(calls.masterFile));
        else {
            const auto defaultFile = dataDir_ + wxFILE_SEP_PATH + "Master.dta";
            if (wxFileName::FileExists(defaultFile)) add(defaultFile);
        }
        return result;
    }

    wxString superCheckPartialPath() const {
        return dataDir_ + wxFILE_SEP_PATH + "SuperCheckPartial.scp";
    }

    int rfDirection() const {
        if (!isAudioMode(settings_.mode)) return 1;
        if (const auto* tci = receiver_.tci()) {
            const auto& mode = tci->modulation();
            if (mode == "LSB" || mode == "DIGL" || mode == "CWL") return -1;
            if (mode == "USB" || mode == "DIGU" || mode == "CWU") return 1;
        }
        return settings_.lowerSideband ? -1 : 1;
    }

    std::int64_t dialFrequency() const {
        if (isTciMode(settings_.mode)) {
            const auto* tci = receiver_.tci();
            return tci ? tci->dialFrequency() : 0;
        }
        return catDial_;
    }

    std::int64_t rfOrigin() const {
        if (settings_.mode == ReceiverMode::SdrConsole)
            return receiver_.running() ? consoleSpectrum_.centerHz : 0;
        if (settings_.mode == ReceiverMode::TciIq)
            return receiver_.running() ? streamCenterHz_ : 0;
        if (settings_.mode == ReceiverMode::TciAf) {
            const auto* tci = receiver_.tci();
            if (!tci || !tci->dialFrequency()) return 0;
            const auto& mode = tci->modulation();
            if (mode == "USB" || mode == "LSB" || mode == "DIGU" || mode == "DIGL")
                return tci->dialFrequency();
            if (mode.empty() || mode == "CW" || mode == "CWU" || mode == "CWL")
                return tci->dialFrequency() - rfDirection() * settings_.pitch;
            return 0; // AF modes with both sidebands do not give an unambiguous RF frequency.
        }
        const auto dial = dialReadFailed_ ? 0 : catDial_;
        if (settings_.mode == ReceiverMode::SdrIq) return settings_.centerHz ? settings_.centerHz : dial;
        return dial > settings_.pitch ? dial - rfDirection() * settings_.pitch : 0;
    }

    Receiver::DecodeRange decoderRange() const {
        if (settings_.mode == ReceiverMode::SdrConsole && !consoleSpectrum_.sampleRate) return {};
        return cwDecodeRange(filterBand(settings_, receiverCoverage()), rfOrigin(), rfDirection(), settings_.misc);
    }

    Receiver::Spectrum filteredSpectrum(Receiver::Spectrum spectrum) const {
        if (!isAudioMode(settings_.mode) || settings_.filterBandwidth == 0) return spectrum;
        const auto source = receiverCoverage();
        const auto filter = filterBand(settings_, source);
        for (std::size_t i = 0; i < spectrum.size(); ++i) {
            const double hz = source.low + (source.high - source.low) * static_cast<double>(i) / (spectrum.size() - 1);
            if (hz < filter.low || hz >= filter.high) spectrum[i] = 0;
        }
        return spectrum;
    }

    void applyDecodeRange(std::optional<std::int64_t> previousOrigin = {}, bool directionChanged = false) {
        if (!receiver_.running()) return;
        const auto origin = rfOrigin();
        const bool rfChanged = directionChanged || (previousOrigin && *previousOrigin != origin);
        const auto shift = !directionChanged && previousOrigin && *previousOrigin && origin
                           && !isAudioMode(settings_.mode) ? *previousOrigin - origin : 0;
        const bool changed = receiver_.configureDecoder(decoderRange(), decoderLimit(settings_.misc), shift);
        if (rfChanged && !changed) receiver_.reset();
        if (changed || rfChanged) {
            updateChannels(receiver_.channels());
            chart_->refreshOverlay();
        }
    }

    void setup() {
        settingsOpen_ = true;
        const auto close = std::unique_ptr<bool, void(*)(bool*)>(&settingsOpen_, [](bool* open) { *open = false; });
        showAppSettings(*this, settings_, superCheckPartialPath(), [this](AppSettings next) {
            auto database = readMasterCalls(next.calls);
            const auto previous = settings_;
            const auto previousOrigin = rfOrigin();
            const auto previousDirection = rfDirection();
            const auto previousBand = filterBand(previous);
            network_.configure(next.network, next.operatorInfo);
            writeAppSettings(*config_, next);
            if (!config_->Flush()) {
                writeAppSettings(*config_, previous);
                network_.configure(previous.network, previous.operatorInfo);
                throw std::runtime_error("Could not save settings.");
            }
            const auto inputSelection = [](const AppSettings& settings) -> const std::wstring& {
                if (settings.audioSource == AudioSource::Application) return settings.playbackApplication;
                if (settings.audioSource == AudioSource::Desktop) return settings.playbackId;
                return settings.inputName;
            };
            const auto consoleOptions = [](const SdrConsoleSettings& console) {
                return std::tie(console.host, console.port, console.listener, console.dllPath);
            };
            const auto tciOptions = [](const AppSettings& settings) {
                const auto& tci = settings.tci;
                const int rate = settings.mode == ReceiverMode::TciIq ? tci.iqSampleRate : tci.afSampleRate;
                return std::tuple{tci.host, tci.port, tci.receiver, rate};
            };
            bool audioChanged = next.mode != previous.mode;
            if (isTciMode(next.mode)) {
                audioChanged |= tciOptions(next) != tciOptions(previous);
            } else if (next.mode == ReceiverMode::SdrConsole) {
                audioChanged |= consoleOptions(next.sdrConsole) != consoleOptions(previous.sdrConsole);
            } else {
                audioChanged |= next.sampleRate != previous.sampleRate ||
                                next.audioSource != previous.audioSource || inputSelection(next) != inputSelection(previous);
            }
            const auto radioOptions = [](const RadioSettings& radio) {
                return std::tie(radio.backend, radio.host, radio.port, radio.rig, radio.n1mmPort, radio.n1mmRadio);
            };
            if (radioOptions(previous.radio) != radioOptions(next.radio) ||
                isTciMode(next.mode) != isTciMode(previous.mode)) {
                catDial_ = 0;
                dialReadFailed_ = false;
                ++radioGeneration_;
#ifdef _WIN32
                n1mmRadio_.reset();
                n1mmError_.clear();
                nextN1mmRead_ = {};
#endif
            }
            const auto spotOptions = [](const NetworkSettings& network) {
                return std::tie(network.tciSpots, network.reuseTciForSpots,
                                network.tciSpotEndpoint.host, network.tciSpotEndpoint.port);
            };
            if (spotOptions(previous.network) != spotOptions(next.network)) resetTciSpotConnection();
            settings_ = std::move(next);
            const auto newBand = filterBand(settings_);
            const bool filterChanged = previousBand.low != newBand.low || previousBand.high != newBand.high;
            masterCalls_ = std::move(database);
            if (!settings_.network.telnet || !settings_.network.commands) loggerStatuses_.clear();
            message_.clear();
            nextDialRead_ = {};
            setWindowTransitions(*this, settings_.misc.disableAnimation);
            if (scope_) setWindowTransitions(*scope_, settings_.misc.disableAnimation);
            if (calls_) setWindowTransitions(*calls_, settings_.misc.disableAnimation);
            const bool restart = audioChanged && capturing();
            try {
                if (audioChanged) {
                    stop();
                    updateChannels({});
                    display_.clear();
                    viewInitialized_ = false;
                }
                if (filterChanged && !audioChanged) {
                    display_.clear();
                    viewInitialized_ = false;
                }
                if (restart) start();
                else applyDecodeRange(previousOrigin, previousDirection != rfDirection());
                updateChannels(receiver_.channels());
            } catch (const std::exception& error) {
                stop();
                updateChannels({});
                message_ = wxGetTranslation(wxString::FromUTF8(error.what()));
            }
        }, [this] {
            masterCalls_ = readMasterCalls(settings_.calls);
            updateChannels(receiver_.channels());
        }, [this](const RadioSettings& radio) {
#ifdef _WIN32
            // Let the test be the sole Morse Skimmer listener on this port.
            if (radio.backend == RadioBackend::N1mm && radio.n1mmPort == settings_.radio.n1mmPort) {
                n1mmRadio_.reset();
                nextN1mmRead_ = {};
            }
#else
            (void)radio;
#endif
        });
    }

    void waterfallSettings() {
        const auto original = appearance_;
        wxDialog dialog(this, wxID_ANY, _("Waterfall Settings"));
        setWindowTransitions(dialog, settings_.misc.disableAnimation);
        auto* layout = new wxBoxSizer(wxVERTICAL);
        const auto slider = [&](const wxString& label, int value) {
            auto* caption = new wxStaticText(&dialog, wxID_ANY, _(label));
            const auto help = label == "Brightness" ? "Adjust the overall brightness of waterfall signals."
                : label == "Contrast" ? "Adjust the difference between weak and strong waterfall signals."
                : "Adjust the waterfall's gamma response for mid-level signal intensity.";
            caption->SetToolTip(_(help));
            layout->Add(caption, 0, wxALL, 8);
            auto* field = new wxSlider(&dialog, wxID_ANY, value, 0, 100, wxDefaultPosition, wxSize(265, -1));
            field->SetToolTip(_(help));
            layout->Add(field, 0, wxLEFT | wxRIGHT | wxEXPAND, 10);
            return field;
        };
        auto* brightness = slider("Brightness", original.brightness);
        auto* contrast = slider("Contrast", original.contrast);
        auto* gamma = slider("Gamma", original.gamma);
        auto* palette = new wxCheckBox(&dialog, wxID_ANY, _("Color palette"));
        palette->SetValue(original.color);
        palette->SetToolTip(_("Show stronger signals in green and yellow. Clear this to use the cyan palette."));
        layout->Add(palette, 0, wxALL, 10);
        auto* scaleRow = new wxBoxSizer(wxHORIZONTAL);
        auto* scaleLabel = new wxStaticText(&dialog, wxID_ANY, _("Frequency scale (Hz per pixel)"));
        auto* scale = new wxSpinCtrl(&dialog, wxID_ANY, {}, wxDefaultPosition, wxDefaultSize,
                                     wxSP_ARROW_KEYS, 1, maxWaterfallScale, waterfallHzPerPixel_);
        scale->SetName(scaleLabel->GetLabel());
        scale->SetToolTip(_("Lower values show a narrower frequency range. Drag or scroll to pan."));
        scaleRow->Add(scaleLabel, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 10);
        scaleRow->Add(scale, 0, wxALIGN_CENTER_VERTICAL);
        layout->Add(scaleRow, 0, wxLEFT | wxRIGHT | wxBOTTOM, 10);
        const auto preview = [&](wxCommandEvent&) {
            appearance_ = {brightness->GetValue(), contrast->GetValue(), gamma->GetValue(), palette->GetValue()};
            display_.configure(appearance_);
            chart_->Refresh(false);
        };
        for (auto* field : {brightness, contrast, gamma}) field->Bind(wxEVT_SLIDER, preview);
        palette->Bind(wxEVT_CHECKBOX, preview);
        layout->Add(dialog.CreateSeparatedButtonSizer(wxOK | wxCANCEL), 0, wxALL | wxEXPAND, 8);
        if (auto* button = dialog.FindWindow(wxID_OK)) button->SetToolTip(_("Save the waterfall settings."));
        if (auto* button = dialog.FindWindow(wxID_CANCEL)) button->SetToolTip(_("Discard changes and close this dialog."));
        dialog.SetSizerAndFit(layout);
        if (dialog.ShowModal() != wxID_OK) {
            appearance_ = original;
            display_.configure(original);
            return;
        }
        config_->Write("/Waterfall/Brightness", static_cast<long>(appearance_.brightness));
        config_->Write("/Waterfall/Contrast", static_cast<long>(appearance_.contrast));
        config_->Write("/Waterfall/Gamma", static_cast<long>(appearance_.gamma));
        config_->Write("/Waterfall/Color", appearance_.color);
        waterfallHzPerPixel_ = scale->GetValue();
        config_->Write("/Waterfall/HzPerPixel", static_cast<long>(waterfallHzPerPixel_));
        if (!config_->Flush()) throw std::runtime_error("Could not save waterfall settings.");
    }

    void finishTciStart() {
        streamCenterHz_ = connectingTci_->centerFrequency();
        tciRevision_ = connectingTci_->tuningRevision();
        tciDial_ = connectingTci_->dialFrequency();
        const int rate = connectingTci_->sampleRate();
        receiver_.start(-1, settings_.mode, {}, decoderLimit(settings_.misc),
                        AudioSource::Recording, {}, rate, std::move(connectingTci_));
        applyDecodeRange();
        display_.clear();
        status();
    }

    void start() {
        if (capturing()) return;
        if (isTciMode(settings_.mode)) {
            connectingTci_ = std::make_unique<TciCapture>(settings_.tci, settings_.mode == ReceiverMode::TciIq);
            message_.clear();
            return;
        }
        if (settings_.mode == ReceiverMode::SdrConsole) {
            consoleSpectrum_ = {};
            auto stream = openSdrConsole(settings_.sdrConsole);
            receiver_.start(-1, settings_.mode, {}, decoderLimit(settings_.misc),
                            AudioSource::Recording, {}, defaultAudioSampleRate, std::move(stream));
            display_.clear();
            return;
        }
        int input = -1;
        if (settings_.audioSource == AudioSource::Recording && !settings_.inputName.empty()) {
            for (const auto& candidate : audioInputs()) {
                auto name = wxString::FromUTF8(candidate.name);
                if (name.empty()) name = wxString(candidate.name.c_str(), wxConvLibc);
                if (name.ToStdWstring() == settings_.inputName) { input = candidate.index; break; }
            }
            if (input < 0) throw std::runtime_error("The selected recording device is unavailable.");
        }
        const auto& playback = settings_.audioSource == AudioSource::Application
            ? settings_.playbackApplication : settings_.playbackId;
        receiver_.start(input, settings_.mode, decoderRange(), decoderLimit(settings_.misc),
                        settings_.audioSource, playback, settings_.sampleRate);
        display_.clear();
        nextDialRead_ = {};
    }

#ifdef _WIN32
    bool usingN1mm() const {
        return !isTciMode(settings_.mode) && settings_.radio.backend == RadioBackend::N1mm;
    }

    void readN1mmDial(std::chrono::steady_clock::time_point now) {
        std::int64_t frequency = 0;
        wxString error;
        try {
            if (!n1mmRadio_) n1mmRadio_ = std::make_unique<N1mmRadio>(settings_.radio);
            frequency = n1mmRadio_->poll(now);
        } catch (const std::exception& failure) {
            n1mmRadio_.reset();
            error = exceptionMessage(failure);
        }
        nextN1mmRead_ = now + (error.empty() ? std::chrono::milliseconds(100) : std::chrono::seconds(5));
        if (frequency == catDial_ && error == n1mmError_) return;
        const auto previousOrigin = rfOrigin();
        catDial_ = frequency;
        n1mmError_ = std::move(error);
        if (previousOrigin != rfOrigin()) applyDecodeRange(previousOrigin);
        status();
    }
#endif

    void request(std::int64_t hz, bool automatic = false, bool remote = false) {
        if (isTciMode(settings_.mode)) {
            if (auto* tci = receiver_.tci()) tci->requestFrequency(hz);
            return;
        }
#ifdef _WIN32
        if (usingN1mm()) {
            if (hz) throw std::runtime_error("N1MM UDP Broadcast is read-only.");
            readN1mmDial(std::chrono::steady_clock::now());
            return;
        }
#endif
        if (pending_.valid()) return;
        if (settings_.radio.backend == RadioBackend::None) { setup(); return; }
        pending_ = std::async(std::launch::async, radioFrequency, settings_.radio, hz);
        pendingRadioGeneration_ = radioGeneration_;
        automaticRead_ = automatic;
        quietRadioRequest_ = automatic || remote;
        if (!automatic) message_ = hz ? _("Tuning receiver...") : _("Reading dial...");
        updateQsyControls();
    }

    const CallsignPresence* callPresenceAt(long row) const {
        if (row < 0) return nullptr;
        const auto id = callsList_->GetItemData(row);
        const auto found = std::find_if(callsPresence_.begin(), callsPresence_.end(),
                                        [id](const CallsignPresence& item) { return item.id == id; });
        return found != callsPresence_.end() ? &*found : nullptr;
    }

    std::int64_t selectedCallFrequency() const {
        if (!callsList_) return 0;
        const auto* presence = callPresenceAt(callsList_->GetNextItem(-1, wxLIST_NEXT_ALL, wxLIST_STATE_SELECTED));
        return presence ? presence->rfHz : 0;
    }

    std::int64_t transcriptFrequency() const {
        if (followVfo_) return 0;
        if (frequencyPin_) return frequencyPin_->rfHz;
        if (!transcript_) return 0;
        if (!transcriptLive_) return transcriptRfHz_;
        const auto origin = rfOrigin();
        return origin ? origin + rfDirection() * transcript_->hz : 0;
    }

    bool canQsy(std::int64_t hz) const {
        if (hz < 1 || hz > 100000000000LL || settingsOpen_) return false;
        return isTciMode(settings_.mode) ? receiver_.tci() != nullptr :
            settings_.radio.backend != RadioBackend::None && !radioReadOnly(settings_.radio.backend) &&
                (!pending_.valid() || automaticRead_) && !queuedQsy_;
    }

    void updateQsyControls() {
        if (callsQsyButton_) callsQsyButton_->Enable(canQsy(selectedCallFrequency()));
        if (transcriptQsyButton_) transcriptQsyButton_->Enable(canQsy(transcriptFrequency()));
    }

    void qsy(std::int64_t hz, wxWindow* parent) {
        if (!canQsy(hz)) return;
        if (!isTciMode(settings_.mode) && settings_.radio.backend == RadioBackend::OmniRig &&
            wxMessageBox(_("OmniRig will tune in simplex mode. Continue?"), _("Tune with OmniRig"),
                         wxYES_NO | wxNO_DEFAULT | messageIcon(wxICON_QUESTION), parent) != wxYES) return;
        if (!canQsy(hz)) return;
        if (pending_.valid() && automaticRead_ && !isTciMode(settings_.mode)) {
            queuedQsy_ = std::pair{radioGeneration_, hz};
            updateQsyControls();
            return;
        }
        sendQsy(hz, parent);
    }

    void sendQsy(std::int64_t hz, wxWindow* parent) {
        try {
            request(hz);
            status();
        } catch (const std::exception& error) {
            wxMessageBox(wxGetTranslation(wxString::FromUTF8(error.what())), _("CAT control"),
                         wxOK | messageIcon(wxICON_WARNING), parent);
        }
    }

    std::string networkCommand(const std::string& command) {
        if (settingsOpen_) return "Settings are open.";
        try {
            std::istringstream tokens(command);
            tokens.imbue(std::locale::classic());
            std::string name;
            tokens >> name;
            const auto atEnd = [&] { return (tokens >> std::ws).eof(); };
            const auto frequency = [&](double scale) {
                double value = 0;
                if (!(tokens >> value) || !std::isfinite(value) || value < 1.0 / scale || value > 1e11 / scale)
                    throw std::runtime_error("Invalid frequency.");
                return static_cast<std::int64_t>(std::llround(value * scale));
            };
            if (name == "SKIMMER/START" && atEnd()) {
                start();
                status();
                chart_->Refresh(false);
                return {};
            }
            if (name == "SKIMMER/STOP" && atEnd()) {
                stop();
                updateChannels({});
                status();
                chart_->Refresh(false);
                return {};
            }
            if (name == "SKIMMER/QSY") {
                const auto hz = frequency(1000);
                if (!atEnd()) return "Usage: SKIMMER/QSY <kHz>";
                if (isTciMode(settings_.mode)) {
                    if (!receiver_.tci()) return "Start the TCI receiver before tuning.";
                    request(hz, false, true);
                    return {};
                }
                if (radioReadOnly(settings_.radio.backend)) return "N1MM UDP Broadcast is read-only.";
                if (pending_.valid()) return "CAT request in progress.";
                if (settings_.radio.backend == RadioBackend::None) return "CAT is disabled.";
                if (settings_.radio.backend == RadioBackend::OmniRig) return "Confirm OmniRig tuning in Morse Skimmer.";
                request(hz, false, true);
                status();
                return {};
            }
            if (name == "SKIMMER/LO_FREQ") {
                if (settings_.mode != ReceiverMode::SdrIq) return "Select SDR I/Q (IF) to set the center frequency.";
                const auto hz = frequency(1);
                if (!atEnd()) return "Usage: SKIMMER/LO_FREQ <Hz>";
                const auto previous = settings_.centerHz;
                const auto previousOrigin = rfOrigin();
                settings_.centerHz = hz;
                try { applyDecodeRange(previousOrigin); }
                catch (...) { settings_.centerHz = previous; throw; }
                updateChannels(receiver_.channels());
                return {};
            }
            if (name == "SKIMMER/SETT" && atEnd()) {
                const auto span = decoderRange();
                const auto origin = rfOrigin();
                std::ostringstream response;
                response.imbue(std::locale::classic());
                constexpr const char* levels[] = {"vlMinimal", "vlNormal", "vlAggressive", "vlParanoid"};
                response << "SETT: " << levels[static_cast<int>(settings_.calls.level)] << ' ';
                if (settings_.network.cqOnly) response << "CQ ";
                if (span && origin) {
                    const auto a = origin + rfDirection() * span->first;
                    const auto b = origin + rfDirection() * span->second;
                    response << std::fixed << std::setprecision(1)
                             << std::min(a, b) / 1000.0 << '-' << std::max(a, b) / 1000.0;
                } else response << "0.0-0.0";
                return response.str();
            }
            if (name == "SKIMMER/STATUS") {
                std::string call, state;
                tokens >> call;
                const auto hz = frequency(1000);
                tokens >> state;
                static const std::map<std::string, unsigned> colors{
                    {"DUPE", 0x57666c}, {"NEWCTY", 0xa72123}, {"BNDCTY", 0x895607}, {"NOTCFM", 0x215785}};
                const auto found = colors.find(state);
                if (!plausibleCall(call) || found == colors.end() || !atEnd())
                    return "Usage: SKIMMER/STATUS <callsign> <kHz> <DUPE|NEWCTY|BNDCTY|NOTCFM>";
                if (loggerStatuses_.size() >= 1024 && !loggerStatuses_.count(call))
                    loggerStatuses_.erase(loggerStatuses_.begin());
                loggerStatuses_[call] = {hz, found->second};
                updateChannels(channels_);
                return {};
            }
            return "Unknown SKIMMER command.";
        } catch (const std::exception& error) {
            return error.what();
        }
    }

    void perform(int action) {
        try {
            switch (action) {
            case wxID_EXIT: Close(); return;
            case Capture:
                if (capturing()) { stop(); updateChannels({}); }
                else start();
                break;
            case Scope:
            case Calls: toggleTool(action); return;
            case Bandmap:
                showBandmap_ = !showBandmap_;
                updatePaneVisibility();
                break;
            case Spectrogram:
                showSpectrogram_ = !showSpectrogram_;
                updatePaneVisibility();
                break;
            case TranscriptView:
                showTranscript_ = !showTranscript_;
                updatePaneVisibility();
                break;
            case ToggleToolbar:
                toolbar_->Show(!toolbar_->IsShown());
                SendSizeEvent();
                break;
            case ToggleMenuBar:
                hideMenuBar();
                break;
            case AlwaysOnTop:
                onTop_ = !onTop_;
                setAlwaysOnTop(*this, onTop_);
                if (scope_) setAlwaysOnTop(*scope_, onTop_);
                if (calls_) setAlwaysOnTop(*calls_, onTop_);
                break;
            case Blind:
                receiver_.setDecoding(blind_);
                blind_ = !blind_;
                updateChannels({});
                break;
            case Clear:
            case DeleteLabels:
                if (action == Clear) { receiver_.reset(); display_.clear(); }
                else receiver_.resetDecoders();
                callsPresence_.clear();
                updateCalls();
                updateChannels({});
                if (action == Clear) select(0);
                break;
            case LanguageSystem:
            case LanguageEnglish:
            case LanguageChinese: {
                const std::string language = action == LanguageChinese ? "zh_CN"
                    : action == LanguageEnglish ? "en" : "system";
                if (settings_.misc.language != language) {
                    const auto previous = settings_.misc.language;
                    settings_.misc.language = language;
                    writeAppSettings(*config_, settings_);
                    if (!config_->Flush()) {
                        settings_.misc.language = previous;
                        writeAppSettings(*config_, settings_);
                        throw std::runtime_error("Could not save the language preference.");
                    }
                    message_ = _("Language saved. Restart Morse Skimmer to apply it.");
                }
                break;
            }
            case Collapse:
                if (followVfo_) setVfoFollow(false);
                select(0);
                showTranscript_ = false;
                updatePaneVisibility();
                break;
            case Setup: if (!settingsOpen_ && (!pending_.valid() || automaticRead_)) setup(); break;
            case Waterfall: waterfallSettings(); break;
            case ReadDial: request(0); break;
            case Tune: {
                if (isTciMode(settings_.mode) ? !receiver_.tci() : pending_.valid()) break;
                if (!isTciMode(settings_.mode) && radioReadOnly(settings_.radio.backend)) break;
                if (!isTciMode(settings_.mode) && settings_.radio.backend == RadioBackend::None) { setup(); break; }
                const auto dial = dialFrequency();
                wxTextEntryDialog dialog(this, _("Dial frequency (Hz)"), _("Tune Receiver"),
                                         dial ? wxString::Format("%lld", static_cast<long long>(dial)) : wxString{});
                setWindowTransitions(dialog, settings_.misc.disableAnimation);
                const auto frequencyHelp = _("Enter the target radio frequency in hertz, from 1 Hz to 100 GHz.");
                dialog.SetToolTip(frequencyHelp);
                for (auto child = dialog.GetChildren().GetFirst(); child; child = child->GetNext()) {
                    if (auto* field = wxDynamicCast(child->GetData(), wxTextCtrl)) {
                        field->SetToolTip(frequencyHelp);
                        break;
                    }
                }
                if (auto* button = dialog.FindWindow(wxID_OK)) button->SetToolTip(_("Send this frequency to the radio."));
                if (auto* button = dialog.FindWindow(wxID_CANCEL)) button->SetToolTip(_("Close without tuning the radio."));
                if (dialog.ShowModal() != wxID_OK) break;
                wxLongLong_t hz;
                if (!dialog.GetValue().ToLongLong(&hz) || hz < 1 || hz > 100000000000LL)
                    throw std::runtime_error("Enter a positive frequency in hertz, up to 100 GHz.");
                qsy(hz, this);
                break;
            }
            case DataFolder: wxLaunchDefaultApplication(dataDir_); break;
            case EmailAuthor:
                if (!wxLaunchDefaultApplication("mailto:BI1XJT@rad1o.cn"))
                    throw std::runtime_error("Could not open the default email application.");
                break;
            case Website:
                if (!wxLaunchDefaultBrowser("https://morse.rad1o.cn"))
                    throw std::runtime_error("Could not open the Morse Skimmer website.");
                break;
            case SourceCode:
                if (!wxLaunchDefaultBrowser("https://github.com/goodspeed34/morseskimmer"))
                    throw std::runtime_error("Could not open the Morse Skimmer source code page.");
                break;
            case Licenses: showLicenses(this); break;
            case wxID_ABOUT: showAbout(this); break;
            default: return;
            }
        } catch (const std::exception& error) {
            wxMessageBox(exceptionMessage(error), _("Morse Skimmer"), wxOK | messageIcon(wxICON_WARNING), this);
        }
        status();
        updateView(chart_->GetClientSize().x, chart_->GetClientSize().y);
        if (visible(scope_)) scopeChart_->Refresh(false);
    }

    void tick() {
        const auto before = network_.users();
        network_.poll([this](const std::string& command) { return networkCommand(command); });
        if (network_.users() != before) status();
        const auto now = std::chrono::steady_clock::now();
        expireCalls(now);
        serviceTciSpotConnection(now);
        try {
#ifdef _WIN32
            if (usingN1mm() && !settingsOpen_ && now >= nextN1mmRead_) readN1mmDial(now);
#endif
            if (settings_.mode == ReceiverMode::SdrConsole && receiver_.running()) {
                const auto info = receiver_.spectrumInfo();
                if (info != consoleSpectrum_) {
                    const auto previousOrigin = rfOrigin();
                    consoleSpectrum_ = info;
                    receiver_.updateCaptureSpectrum(info);
                    applyDecodeRange(previousOrigin);
                    chart_->refreshOverlay();
                    status();
                }
            }
            if (connectingTci_) {
                connectingTci_->service();
                if (connectingTci_->ready()) finishTciStart();
            }
            if (auto* tci = receiver_.tci()) {
                tci->service();
                if (tciRevision_ != tci->tuningRevision()) {
                    const auto previousOrigin = rfOrigin();
                    tciRevision_ = tci->tuningRevision();
                    streamCenterHz_ = tci->centerFrequency();
                    if (settings_.mode == ReceiverMode::TciIq) {
                        const int rate = tci->sampleRate();
                        receiver_.updateCaptureSpectrum({streamCenterHz_, rate});
                        applyDecodeRange(previousOrigin);
                    } else {
                        display_.clear();
                        receiver_.reset();
                        applyDecodeRange();
                        updateChannels(receiver_.channels());
                    }
                    chart_->refreshOverlay();
                    status();
                }
                if (tciDial_ != tci->dialFrequency()) {
                    tciDial_ = tci->dialFrequency();
                    status();
                }
            }
            syncWaterfallView();
            if (receiver_.poll()) {
                const auto& frames = receiver_.spectrumFrames();
                display_.append(receiver_.waterfallBins(), receiver_.waterfallFrames(), plot_.rfCenterHz);
                if (now >= nextChannelRead_) {
                    updateChannels(receiver_.channels());
                    nextChannelRead_ = now + std::chrono::milliseconds(75);
                }
                if (!frames.empty()) {
                    network_.spectrum(filteredSpectrum(frames.back()), receiverCoverage(), rfOrigin(), rfDirection());
                    chart_->refreshHistory();
                    if (visible(scope_) && now >= nextScopePaint_) {
                        scopeChart_->Refresh(false);
                        nextScopePaint_ = now + std::chrono::milliseconds(30);
                    }
                }
            }
        } catch (const std::exception& error) {
            stop();
            updateChannels({});
            status();
            wxMessageBox(exceptionMessage(error), isTciMode(settings_.mode) ? _("TCI receiver") : _("Audio input"),
                         wxOK | messageIcon(wxICON_WARNING), this);
        }
        if (pending_.valid() && pending_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            const auto previousOrigin = rfOrigin();
            try {
                const auto updated = pending_.get();
                if (pendingRadioGeneration_ == radioGeneration_) {
                    catDial_ = updated;
                    dialReadFailed_ = false;
                    if (previousOrigin != rfOrigin()) applyDecodeRange(previousOrigin);
                    if (!automaticRead_) message_ = _("Dial ready");
                }
            } catch (const std::exception& error) {
                if (pendingRadioGeneration_ == radioGeneration_) {
                    dialReadFailed_ = true;
                    if (previousOrigin != rfOrigin()) {
                        try { applyDecodeRange(previousOrigin); }
                        catch (const std::exception&) { receiver_.stop(); updateChannels({}); }
                    }
                    if (!quietRadioRequest_)
                        wxMessageBox(exceptionMessage(error), _("CAT control"), wxOK | messageIcon(wxICON_WARNING), this);
                    if (!automaticRead_) message_ = _("Radio request failed");
                }
            }
            nextDialRead_ = now + (dialReadFailed_ ? std::chrono::seconds(5) : std::chrono::seconds(1));
            status();
        }
        if (queuedQsy_ && !pending_.valid() && !settingsOpen_) {
            const auto [generation, hz] = *queuedQsy_;
            queuedQsy_.reset();
            if (generation == radioGeneration_ && !isTciMode(settings_.mode) && canQsy(hz))
                sendQsy(hz, this);
            updateQsyControls();
        }
        const bool autoReadDial = (followVfo_ && !isTciMode(settings_.mode)) ||
            (settings_.mode == ReceiverMode::SdrIq && settings_.centerHz == 0) ||
            (settings_.mode == ReceiverMode::Audio &&
             (network_.listening() || settings_.network.spectrum || settings_.misc.cwOnly ||
              (settings_.network.tciSpots && !settings_.network.reuseTciForSpots)));
        if (autoReadDial && !settingsOpen_ && !pending_.valid() && now >= nextDialRead_ &&
            receiver_.running() && settings_.radio.backend != RadioBackend::None &&
            !radioReadOnly(settings_.radio.backend)) {
            request(0, true);
        }
        if (updateVfoTarget()) {
            if (frequencyPin_) syncFrequencyPin();
            updateTranscript(true);
            chart_->refreshOverlay();
            if (visible(scope_)) scopeChart_->Refresh(false);
        }
        syncWaterfallView();
        inputMeter_->update(receiver_.inputLevel(), receiver_.running());
    }

    Receiver receiver_;
    std::unique_ptr<TciCapture> connectingTci_;
    SignalDisplay display_;
    AppSettings settings_;
    SkimmerNetwork network_;
    CallsDatabase masterCalls_;
    std::map<std::string, std::pair<std::int64_t, unsigned>> loggerStatuses_;
    WaterfallSettings appearance_;
    int waterfallHzPerPixel_ = defaultWaterfallScale;
    bool heightLimitPending_ = false;
    wxString dataDir_, message_, tciSpotError_;
    std::unique_ptr<TciSpotClient> spotTci_;
    std::chrono::steady_clock::time_point nextTciSpotConnect_;
    std::unique_ptr<wxFileConfig> config_;
    wxTimer timer_;
    WaterfallCanvas* chart_ = nullptr;
    Chart* scopeChart_ = nullptr;
    wxToolBar* toolbar_ = nullptr;
    std::unique_ptr<wxMenuBar> hiddenMenuBar_;
    wxButton* dialButton_ = nullptr;
    InputLevelMeter* inputMeter_ = nullptr;
    int inputGainDb_ = 0;
    wxBitmap startIcon_, stopIcon_;
    bool shownRunning_ = false;
    wxFrame *scope_ = nullptr, *calls_ = nullptr;
    wxListCtrl* callsList_ = nullptr;
    std::vector<CallsignPresence> callsPresence_;
    std::map<std::uint64_t, std::map<std::string, std::uint64_t>> callsSeen_;
    std::uint64_t nextCallId_ = 0, callsGeneration_ = 0;
    wxButton* callsQsyButton_ = nullptr;
    wxPanel* transcriptPane_ = nullptr;
    wxPanel* bandmapHeading_ = nullptr;
    wxStaticText* waterfallHeading_ = nullptr;
    wxStaticText* transcriptDetails_ = nullptr;
    wxButton* pinButton_ = nullptr;
    wxToggleButton* followVfoButton_ = nullptr;
    bool followVfo_ = false;
    wxButton* transcriptQsyButton_ = nullptr;
    wxButton* transcriptFontMenuButton_ = nullptr;
    int transcriptFontSize_ = transcriptFontDefaultPt;
    wxTextCtrl* transcriptText_ = nullptr;
    bool showBandmap_ = true, showSpectrogram_ = true, showTranscript_ = true;
    bool onTop_ = false, blind_ = false, viewInitialized_ = false, transcriptLive_ = false;
    BandmapLayout plot_;
    std::optional<int> viewedVfoOffset_;
    ReceiverBand waterfallBand_ = receiverBand(ReceiverMode::Audio);
    int bandmapMinWidth_ = 155;
    BandmapLabelMode labelMode_ = BandmapLabelMode::VerifiedCalls;
    bool filteringLabels_ = true, showReports_ = false;
    std::optional<int> dragY_;
    int dragButton_ = wxMOUSE_BTN_NONE;
    int wheel_ = 0;
    std::vector<Channel> channels_;
    std::optional<Channel> transcript_;
    Channel transcriptHistory_{};
    std::optional<std::uint64_t> selectedTranscriptGeneration_;
    std::optional<FrequencyPin> frequencyPin_;
    std::int64_t transcriptRfHz_ = 0;
    std::vector<CallsignSpan> transcriptSpans_;
    std::future<std::int64_t> pending_;
#ifdef _WIN32
    std::unique_ptr<N1mmRadio> n1mmRadio_;
    std::chrono::steady_clock::time_point nextN1mmRead_;
    wxString n1mmError_;
#endif
    std::optional<std::pair<unsigned, std::int64_t>> queuedQsy_;
    std::int64_t catDial_ = 0;
    std::int64_t streamCenterHz_ = 0, tciDial_ = 0;
    CaptureSpectrum consoleSpectrum_;
    std::uint64_t tciRevision_ = 0;
    unsigned pendingRadioGeneration_ = 0, radioGeneration_ = 0;
    bool settingsOpen_ = false, automaticRead_ = false, quietRadioRequest_ = false, dialReadFailed_ = false;
    std::chrono::steady_clock::time_point nextChannelRead_, nextScopePaint_, nextDialRead_;
};

class MorseSkimmerApp final : public wxApp {
public:
    bool OnInit() override {
        SetAppName("Morse Skimmer");
        try {
            auto* frame = new MainWindow;
            frame->Show();
            return true;
        } catch (const std::exception& error) {
            wxMessageBox(wxGetTranslation(wxString::FromUTF8(error.what())), _("Morse Skimmer"), wxOK | messageIcon(wxICON_ERROR));
            return false;
        }
    }
};
} // namespace

wxIMPLEMENT_APP(MorseSkimmerApp);
