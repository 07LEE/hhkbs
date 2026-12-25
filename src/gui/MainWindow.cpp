#include "gui/MainWindow.h"
#include "gui/Theme.h"
#include "gui/DialogWidgets.h"
#include "gui/KeyboardWidget.h"
#include "device/DeviceDiscovery.h"
#include "keymap/BackupFiles.h"
#include "keymap/KeyboardLayout.h"
#include "keymap/ProfileFiles.h"
#include "keymap/ScanCodeCatalog.h"
#include <imgui.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <exception>
#include <functional>
#include <spawn.h>
#include <sys/wait.h>
#include <utility>

using hhkbs::keymap::Keymap;
using hhkbs::keymap::KeyboardLayout;

namespace {

constexpr const char* layerNames[] = {"Base", "Fn1", "Fn2", "Fn3"};

// The legend printed on a key, e.g. "Esc" or "Left side Up".
std::string keyName(std::size_t slot)
{
    for (const auto* keys : {&KeyboardLayout::usStudio(), &KeyboardLayout::gesturePads()})
        for (const auto& key : *keys)
            if (key.slot == slot) return key.legend;
    return "Key " + std::to_string(slot);
}

enum class OpenResult { Opened, NoOpener, Failed };

// Runs xdg-open in the background. The path is passed as an argument, never spliced into a command line. The shell
// that would run it also says whether it exists, so there is one place that looks.
OpenResult openFolder(const std::filesystem::path& folder)
{
    const std::string command = "command -v xdg-open >/dev/null 2>&1 || exit 127; xdg-open \"$1\" >/dev/null 2>&1 &";
    const char* argv[] = {"sh", "-c", command.c_str(), "sh", folder.c_str(), nullptr};
    pid_t child = 0;
    if (::posix_spawnp(&child, "sh", nullptr, nullptr, const_cast<char* const*>(argv), environ) != 0) return OpenResult::Failed;
    int status = 0;
    if (::waitpid(child, &status, 0) != child || !WIFEXITED(status)) return OpenResult::Failed;
    if (WEXITSTATUS(status) == 127) return OpenResult::NoOpener;
    return WEXITSTATUS(status) == 0 ? OpenResult::Opened : OpenResult::Failed;
}

}  // namespace

MainWindow::MainWindow(bool demoMode)
    : demo_(demoMode)
{
    std::error_code error;
    directory_ = std::filesystem::current_path(error);
    if (error) directory_ = "/";
    if (const char* home = std::getenv("HOME"); home && std::filesystem::is_directory(home, error))
        directory_ = home;
    if (demoMode) {
        work_.keymap.load(KeyboardLayout::demoProfile());
        work_.savedBytes = work_.keymap.toBytes();
        work_.loaded = true;
        status_ = "Demo profile";
        work_.summary = "Offline US profile / Changes are kept in memory";
    } else beginScan();
}

void MainWindow::beginScan(std::optional<std::uint16_t> target, const bool reconnect, const bool anyKeyboard,
                           const bool quiet)
{
    if (scan_.valid()) {
        if (!reconnect && !quiet) message_ = "The keyboard is still being checked. Try again in a moment.";
        return;
    }
    reconnectScan_ = reconnect;
    if (!reconnect && !quiet) {
        status_ = "Searching...";
        message_ = "Checking available HID interfaces...";
    }
    // A profile chosen on the keyboard that is on screen is read from that keyboard, not from whichever answers first,
    // and bringing the connection back means the same keyboard. Reading again on request takes whichever keyboard
    // answers, since that is how a different one is picked up.
    const std::string serial = reconnect || (target && !anyKeyboard) ? work_.keyboardSerial : std::string();
    scan_ = std::async(std::launch::async, hhkbs::app::scanKeyboard, std::ref(hhkbs::app::hidrawAccess()), target, reconnect, serial);
}

// The connection to the keyboard that answered a scan: where it is, how it is reached, and the pads it reported.
void MainWindow::attachKeyboard(const ScanResult& result)
{
    disconnected_ = false;
    bluetooth_ = result.bluetooth;
    pads_.start(result.path);
    wasListening_ = true;
    for (std::size_t pad = 0; pad < result.pads.size(); ++pad)
        if (result.pads[pad]) pads_.set(pad, *result.pads[pad]);
}

void MainWindow::pollScan()
{
    if (!scan_.valid() || scan_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    try {
        auto result = scan_.get();
        if (reconnectScan_) {
            // A probe that finds nothing keeps trying; it only speaks up when the keyboard is there but unusable.
            if (result.path.empty()) {
                if (result.status != "No device") { status_ = result.status; message_ = result.detail; }
                return;
            }
            // The editor content is left alone, edited or not.
            attachKeyboard(result);
            status_ = result.status;
            message_.clear();
            return;
        }
        if (!result.bytes.empty() && work_.keyboardChanged(result.serial) && work_.stashedUnsaved()) {
            // The work put aside belongs to the keyboard that was read before; showing the new one would lose it.
            status_ = "Different keyboard";
            message_ = "Another keyboard is connected, but " + work_.stashedUnsavedList() +
                       " hold unsaved work from the previous one. Save or discard it, then read again.";
            return;
        }
        status_ = result.status;
        message_ = result.detail;
        if (!result.bytes.empty()) {
            work_.adoptKeyboardProfile(result.profile.value_or(0), result.bytes, result.serial);
            attachKeyboard(result);
            work_.summary = result.detail;
            message_.clear();
        } else if (result.status == "No device" || result.status == "Permission required") {
            // Nothing to talk to yet: keep an eye on the interfaces and pick the keyboard up when it shows.
            disconnected_ = true;
            seenPaths_.clear();
            nextProbe_ = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        }
    } catch (const std::exception& error) { status_ = "Profile error"; message_ = error.what(); }
}

void MainWindow::beginPadChange(const std::size_t pad, const bool on)
{
    if (busy() || demo_) return;
    status_ = "Switching pad...";
    message_.clear();
    pad_ = std::async(std::launch::async, hhkbs::app::changePad, std::ref(hhkbs::app::hidrawAccess()), pad, on, work_.keyboardSerial);
}

void MainWindow::pollPadChange()
{
    if (!pad_.valid() || pad_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    const auto result = pad_.get();
    if (result.ok) {
        pads_.set(result.pad, result.on);
        status_ = "Connected";
    } else {
        status_ = "Pad change failed";
        message_ = result.message;
    }
}

void MainWindow::pollConnection()
{
    // Writes reopen the interface and may briefly disturb the listener, so only judge while nothing is running. A probe
    // that is running when a dialog's button is pressed would make that press do nothing, so none starts under a dialog.
    if (busy() || dialog_ != Dialog::None) return;
    if (disconnected_) {
        const auto now = std::chrono::steady_clock::now();
        if (now < nextProbe_) return;
        nextProbe_ = now + std::chrono::seconds(1);
        // Looking at the interfaces costs the keyboard nothing. A freshly connected keyboard is left alone until
        // they have stopped changing for a few seconds; talking to it while it is still coming up can freeze it.
        std::vector<std::filesystem::path> paths;
        for (const auto& item : hhkbs::device::DeviceDiscovery::findHhkbStudioInterfaces()) paths.push_back(item.path);
        if (paths != seenPaths_) { seenPaths_ = paths; settledAt_ = now + std::chrono::seconds(3); }
        if (paths.empty() || now < settledAt_) return;
        nextProbe_ = now + std::chrono::seconds(2);
        // With nothing on screen yet the keyboard is read, as at startup; otherwise only the connection comes back.
        if (work_.loaded) beginScan(work_.selected, true);
        else beginScan(std::nullopt, false, false, true);
        return;
    }
    if (!wasListening_ || pads_.listening()) return;
    wasListening_ = false;
    disconnected_ = true;
    seenPaths_.clear();
    nextProbe_ = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    status_ = "Disconnected";
    message_ = "The keyboard connection was lost. It reconnects by itself; press the refresh button to read the profile again.";
}

void MainWindow::beginApply()
{
    if (demo_ || !work_.loaded) return;
    if (busy()) { message_ = "The keyboard is busy. Apply again in a moment."; return; }
    std::vector<std::pair<std::uint16_t, std::vector<std::uint8_t>>> jobs;
    for (std::uint16_t i = 0; i < 4; ++i)
        if (applyPick_[i])
            if (const auto* keymap = work_.draft(i)) jobs.emplace_back(i, keymap->toBytes());
    if (jobs.empty()) return;
    status_ = "Applying...";
    message_ = "Writing to the keyboard. Do not unplug it.";
    apply_ = std::async(std::launch::async, hhkbs::app::applyProfiles, std::ref(hhkbs::app::hidrawAccess()), std::move(jobs), work_.keyboardSerial);
}

void MainWindow::pollApply()
{
    if (!apply_.valid() || apply_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    try {
        const auto result = apply_.get();
        message_ = result.message;
        // A written profile now holds its work, so it stops counting as changed.
        for (const auto profile : result.written) work_.markWritten(profile, result.bytes[profile]);
        status_ = result.ok ? "Applied" : "Apply failed";
    } catch (const std::exception& error) { status_ = "Apply failed"; message_ = error.what(); }
}

// Reads the profiles that have changes, so the Apply dialog can list what would change on each. Writing is USB only,
// so there is nothing to preview over Bluetooth.
void MainWindow::beginPreview()
{
    if (busy() || demo_ || bluetooth_) return;
    const auto profiles = work_.editedProfiles();
    if (profiles.empty()) { previewDone_ = true; return; }
    preview_ = std::async(std::launch::async, hhkbs::app::readProfiles, std::ref(hhkbs::app::hidrawAccess()), profiles, work_.keyboardSerial);
}

void MainWindow::pollPreview()
{
    if (!preview_.valid() || preview_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    const auto result = preview_.get();
    previews_ = {};
    for (const auto& read : result.profiles) {
        auto& preview = previews_[read.profile];
        preview.read = true;
        preview.error = read.error;
        if (!read.error.empty()) continue;
        try {
            if (const auto* keymap = work_.draft(read.profile))
                preview.changes = hhkbs::keymap::diffProfiles(Keymap(read.bytes).layers(), keymap->layers());
        } catch (const std::exception& error) { preview.error = error.what(); }
    }
    previewDone_ = true;
}

void MainWindow::requestClose() { closeRequested_ = true; }

void MainWindow::reportError(const std::string& text)
{
    status_ = "Error";
    message_ = text;
}

// A request to close waits for whatever is running on the keyboard, which is never interrupted, and is then asked
// about unsaved work like any other close. A dialog that is open has the window's attention, so the request is let go.
void MainWindow::pollClose()
{
    if (!closeRequested_) return;
    if (busy()) {
        // The warning not to unplug the keyboard stays up while it is being written.
        if (!apply_.valid()) message_ = "Closing as soon as the keyboard operation is done.";
        return;
    }
    closeRequested_ = false;
    if (dialog_ == Dialog::None) request(Action::Close);
}
// Each profile keeps its own work: leaving one for another puts it aside and shows the other's, which is read from
// the keyboard only the first time.
void MainWindow::selectProfile(std::uint16_t profile)
{
    if (busy() || demo_ || profile == work_.selected) return;
    if (work_.stashed[profile]) {
        work_.stashShown();
        work_.showStashed(profile);
        message_.clear();
        return;
    }
    if (work_.readWouldDiscard(profile)) {
        // What is on screen did not come from the keyboard, so reading replaces it: unsaved edits get their chance.
        pendingProfile_ = profile;
        request(Action::SelectProfile);
        return;
    }
    beginScan(profile);
}
void MainWindow::request(Action action)
{
    // Closing loses the work on every profile; the other actions only replace the one on screen.
    if (action == Action::Close ? work_.anyUnsaved() : work_.unsaved()) openUnsaved(action);
    else perform(action);
}
// Asks what to do with the unsaved work before `action`. When closing, the profile that has some is brought on screen.
void MainWindow::openUnsaved(Action action)
{
    if (action == Action::Close && work_.showFirstUnsaved()) message_.clear();
    pending_ = action;
    dialogError_.clear();
    dialog_ = Dialog::Unsaved;
}
void MainWindow::perform(Action action)
{
    // Reading again with unsaved edits left on screen (they were not saved, and the choice was to go on) shows the
    // same profile from the keyboard; otherwise it follows the profile the keyboard is on.
    if (action == Action::Read) beginScan(work_.unsaved() ? work_.selected : std::nullopt, false, true);
    else if (action == Action::SelectProfile) {
        if (const auto profile = std::exchange(pendingProfile_, std::nullopt)) beginScan(*profile);
    }
    else if (action == Action::Discard) {
        work_.keymap.reset();
        work_.savedBytes = work_.keymap.toBytes();  // it is the keyboard's content again, so there is nothing left to lose
    }
    else if (action == Action::LoadFile) {
        if (!importFile(std::exchange(pendingFile_, {}))) { message_ = dialogError_; dialogError_.clear(); }
    }
    else if (action == Action::LoadBackup && pendingBackup_) {
        const auto entry = *pendingBackup_;
        pendingBackup_.reset();
        if (!loadBackup(entry)) { message_ = dialogError_; dialogError_.clear(); }
    }
    else if (action == Action::Close) {
        // After saving one profile, the next one with unsaved work is asked about, until none is left.
        if (work_.anyUnsaved()) openUnsaved(Action::Close);
        else close_ = true;
    }
}
void MainWindow::openSave()
{
    dialog_ = Dialog::Save;
    dialogError_.clear();
    saveTag_[0] = '\0';
}
// A file goes into the editor like a backup does: unsaved edits get their chance to be saved first.
void MainWindow::requestImport(const std::filesystem::path& path)
{
    pendingFile_ = path;
    request(Action::LoadFile);
}
bool MainWindow::importFile(const std::filesystem::path& path)
{
    try {
        work_.loadContent(hhkbs::keymap::readProfile(path), "Imported " + path.filename().string());
        status_ = "Imported profile";
        message_.clear();
        directory_ = path.parent_path();
        finishDialog();
        return true;
    } catch (const std::exception& error) { dialogError_ = error.what(); }
    return false;
}
void MainWindow::dropFiles(const std::vector<std::filesystem::path>& paths)
{
    for (const auto& path : paths) {
        if (path.extension() == ".toml") { droppedFile_ = path; return; }
    }
    message_ = "Only .toml profiles can be dropped here.";
}
void MainWindow::pollDrop()
{
    if (droppedFile_.empty()) return;
    // A dialog or a running keyboard operation has the window's attention; the file is set aside, not imported.
    if (dialog_ != Dialog::None || busy()) return;
    requestImport(std::exchange(droppedFile_, {}));
}
// The profiles with changes are listed, and all of them are picked to start with.
void MainWindow::openApply()
{
    const auto edited = work_.editedProfiles();
    applyPick_.fill(false);
    for (const auto profile : edited) applyPick_[profile] = true;
    applyView_ = edited.empty() ? 0 : edited.front();
    if (work_.selected && std::find(edited.begin(), edited.end(), *work_.selected) != edited.end()) applyView_ = *work_.selected;
    previewDone_ = false;
    previews_ = {};
    dialogError_.clear();
    dialog_ = Dialog::Apply;
}
void MainWindow::openBackups(bool manage)
{
    backupList_.reload();
    filesDir_.clear();  // the Import tab reads its folder again
    confirmDelete_ = false;
    dialogError_.clear();
    selectTab_ = manage ? BackupTab::Manage : BackupTab::Restore;
    dialog_ = Dialog::Backups;
}
void MainWindow::requestLoadBackup(const hhkbs::keymap::BackupEntry& entry)
{
    // Loading replaces the editor, so unsaved edits get the usual chance to be exported first.
    pendingBackup_ = entry;
    // A backup goes into the profile on screen, and it is written there by Apply; one of another profile is asked about.
    if (work_.selected && entry.profile && *entry.profile != *work_.selected) {
        dialogError_.clear();
        dialog_ = Dialog::BackupProfile;
        return;
    }
    request(Action::LoadBackup);
}
void MainWindow::drawBackupProfile()
{
    if (!pendingBackup_ || !pendingBackup_->profile || !work_.selected) { cancelDialog(); return; }
    const int from = *pendingBackup_->profile + 1, into = *work_.selected + 1;
    dialog::title("Load a backup of another profile");
    ImGui::TextWrapped("This backup was taken from Profile %d. It goes into Profile %d, which is on screen, and Apply "
                       "writes it there.", from, into);
    dialog::error(dialogError_);
    const std::string load = "Load into Profile " + std::to_string(into);
    const int hit = dialog::footer({{"Back"}, {load.c_str(), true}});
    if (hit == 0) {
        pendingBackup_.reset();
        dialog_ = Dialog::Backups;
        selectTab_ = BackupTab::Restore;
    } else if (hit == 1) {
        // As if Load had been pressed in the Backups window: an error is shown there.
        dialog_ = Dialog::Backups;
        request(Action::LoadBackup);
    }
}
bool MainWindow::loadBackup(const hhkbs::keymap::BackupEntry& entry)
{
    try {
        const std::string of = entry.profile ? "of Profile " + std::to_string(*entry.profile + 1) + " " : "";
        work_.loadContent(hhkbs::keymap::readProfile(entry.path),
                          std::string("Backup ") + (entry.tag.empty() ? "" : "\"" + entry.tag + "\" ") + of
                              + "from " + entry.timestamp);
        status_ = "Loaded backup";
        message_.clear();
        finishDialog();
        return true;
    } catch (const std::exception& error) { dialogError_ = error.what(); }
    return false;
}
void MainWindow::openBackupFolder()
{
    switch (openFolder(backupList_.directory())) {
    case OpenResult::NoOpener:
        dialogError_ = "xdg-open was not found. Open " + backupList_.directory().string() + " yourself.";
        break;
    case OpenResult::Failed: dialogError_ = "Could not open the folder."; break;
    case OpenResult::Opened: dialogError_.clear(); break;
    }
}
// The list fills the dialog down to what sits under it (`belowList`), and an error message under the list takes its
// own height from the list. So nothing under the list ever floats away from it, whatever the dialog shows.
void MainWindow::drawBackupList(const float belowList)
{
    const auto& folder = backupList_.directory();
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("%s", folder.c_str());
    // The button that opens the folder sits on the line that names it.
    const auto& style = ImGui::GetStyle();
    const float width = ImGui::CalcTextSize("Open folder").x + style.FramePadding.x * 2;
    ImGui::SameLine(ImGui::GetWindowWidth() - style.WindowPadding.x - width);
    std::error_code folderError;
    ImGui::BeginDisabled(!std::filesystem::is_directory(folder, folderError));
    if (ImGui::Button("Open folder")) openBackupFolder();
    ImGui::EndDisabled();
    const float errorHeight = dialogError_.empty() ? 0.f
        : ImGui::CalcTextSize(dialogError_.c_str(), nullptr, false, ImGui::GetContentRegionAvail().x).y + style.ItemSpacing.y;
    ImGui::BeginChild("Backups", ImVec2(0, -(belowList + errorHeight)), ImGuiChildFlags_Borders,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    if (backupList_.entries.empty()) ImGui::TextDisabled("No backups yet. One is saved before every apply, or press Save.");
    // A table: the date it was saved and the profile it was taken from (dimmed), and the tag (bright, blank when there
    // is none).
    if (!backupList_.entries.empty() && ImGui::BeginTable("BackupRows", 3, ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg)) {
        ImGui::TableSetupColumn("Saved", ImGuiTableColumnFlags_WidthFixed, ImGui::CalcTextSize("0000-00-00 00:00:00").x + theme::dp(24.f));
        ImGui::TableSetupColumn("Profile", ImGuiTableColumnFlags_WidthFixed, ImGui::CalcTextSize("Profile").x + theme::dp(24.f));
        ImGui::TableSetupColumn("Tag", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupScrollFreeze(0, 1);
        // Each header is centered over what its column holds: the date and the whole tag column.
        const auto header = [](const char* text, float over) {
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.f, (over - ImGui::CalcTextSize(text).x) / 2));
            ImGui::TextDisabled("%s", text);
        };
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        header("Saved", ImGui::CalcTextSize("0000-00-00 00:00:00").x);
        ImGui::TableSetColumnIndex(1);
        header("Profile", ImGui::CalcTextSize("Profile").x);
        ImGui::TableSetColumnIndex(2);
        header("Tag", ImGui::GetContentRegionAvail().x);
        for (std::size_t i=0; i<backupList_.entries.size(); ++i) {
            const auto& entry = backupList_.entries[i];
            ImGui::PushID(static_cast<int>(i));
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
            if (ImGui::Selectable(entry.timestamp.c_str(), backupList_.choice == i, ImGuiSelectableFlags_SpanAllColumns)) backupList_.choice = i;
            ImGui::TableSetColumnIndex(1);
            const std::string profile = entry.profile ? std::to_string(*entry.profile + 1) : "-";
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (ImGui::CalcTextSize("Profile").x - ImGui::CalcTextSize(profile.c_str()).x) / 2);
            ImGui::TextUnformatted(profile.c_str());
            ImGui::PopStyleColor();
            ImGui::TableSetColumnIndex(2);
            ImGui::TextUnformatted(entry.tag.c_str());
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    ImGui::EndChild();
}
void MainWindow::drawBackups()
{
    dialog::title("Backups", "A backup is saved before every apply, and when you press Save.");
    if (!ImGui::BeginTabBar("BackupTabs")) return;
    const bool chosen = backupList_.choice.has_value();
    // What is under the list: the row of buttons, and in the Manage tab the tag row too (plus the gaps between them).
    const auto& style = ImGui::GetStyle();
    const float footerBelow = style.ItemSpacing.y * 2 + ImGui::GetFrameHeight() + theme::dp(2.f);
    const float tagRowBelow = ImGui::GetFrameHeight() + style.ItemSpacing.y;
    // The tab to come up on is asked for once: when the window opens, and when coming back from a delete or clean-up.
    const auto wanted = std::exchange(selectTab_, std::nullopt);
    const auto flagsFor = [&](BackupTab tab) { return wanted == tab ? ImGuiTabItemFlags_SetSelected : ImGuiTabItemFlags_None; };
    if (ImGui::BeginTabItem("Import", nullptr, flagsFor(BackupTab::Import))) {
        dialog::hint("Load a .toml profile from a file into the editor. You can also drop one on the window.");
        drawImportTab(footerBelow);
        ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem("Restore", nullptr, flagsFor(BackupTab::Restore))) {
        dialog::hint("Load a backup into the editor. It is written to the keyboard only when you apply it there.");
        drawBackupList(footerBelow);
        dialog::error(dialogError_);
        dialog::pinFooter();
        // The actions start at the left edge, Close is always at the right edge, on every tab.
        const int hit = dialog::footer({{"Load into editor", true, false, chosen}, {"Load default keymap"}}, {{"Close"}});
        if (hit == 0) requestLoadBackup(backupList_.entries[*backupList_.choice]);
        else if (hit == 1) dialog_ = Dialog::Defaults;
        else if (hit == 2) cancelDialog();
        ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem("Manage", nullptr, flagsFor(BackupTab::Manage))) {
        dialog::hint("Tag or delete backups. HHKBS never deletes them on its own.");
        drawBackupList(footerBelow + tagRowBelow);
        // The tag box follows the chosen backup and starts from its current tag; saving it blank removes the tag.
        backupList_.followChosenTag();
        // Everything that acts on the chosen backup is on this one line: its tag, and deleting it.
        ImGui::BeginDisabled(!chosen);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Tag");
        ImGui::SameLine();
        const auto buttonWidth = [&](const char* label) { return ImGui::CalcTextSize(label).x + style.FramePadding.x * 2; };
        // Save tag belongs to the input, so it sits close to it; Delete keeps the usual gap so it is not hit by mistake.
        const float tagGap = theme::dp(4.f);
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - buttonWidth("Save tag") - buttonWidth("Delete") - tagGap - style.ItemSpacing.x);
        const bool entered = ImGui::InputText("##tag", backupList_.tagInput.data(), backupList_.tagInput.size(), ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::SameLine(0, tagGap);
        const bool saveClicked = ImGui::Button("Save tag");
        ImGui::SameLine();
        dialog::pushAccent(true);
        const bool deleteClicked = ImGui::Button("Delete");
        dialog::popAccent();
        ImGui::EndDisabled();
        if (chosen && (entered || saveClicked)) saveBackupTag();
        if (chosen && deleteClicked) { confirmDelete_ = true; ImGui::OpenPopup("Delete backup"); }
        dialog::error(dialogError_);
        dialog::pinFooter();
        const int hit = dialog::footer({{"Clean up...", false, false, !backupList_.entries.empty()}}, {{"Close"}});
        if (hit == 0) dialog_ = Dialog::CleanBackups;
        else if (hit == 1) cancelDialog();
        drawDeleteBackup();
        ImGui::EndTabItem();
    }
    ImGui::EndTabBar();
}
void MainWindow::saveBackupTag()
{
    try { backupList_.saveChosenTag(); }
    catch (const std::exception& error) { dialogError_ = error.what(); return; }
    dialogError_.clear();
}
void MainWindow::drawCleanBackups()
{
    dialog::title("Clean up backups");
    dialog::hint("Keep the newest backups and delete the rest. Tagged ones are kept.");
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Keep the newest");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(theme::dp(110.f));
    ImGui::InputInt("##keep", &backupList_.keep);
    backupList_.keep = std::clamp(backupList_.keep, 1, 999);
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("backups");
    const auto surplus = backupList_.surplus();
    ImGui::TextWrapped("%zu of %zu backups will be deleted.", surplus.size(), backupList_.entries.size());
    dialog::error(dialogError_);
    dialog::pinFooter();
    const int hit = dialog::footer({{"Back"}, {"Delete backups", false, true, !surplus.empty()}});
    if (hit == 0) { dialog_ = Dialog::Backups; selectTab_ = BackupTab::Manage; }
    else if (hit == 1) {
        const auto cleaned = backupList_.deleteSurplus();
        openBackups(true);
        message_ = std::to_string(cleaned.deleted) + " backup(s) deleted";
        dialogError_ = cleaned.firstError;
    }
}
// The confirmation opens as its own small popup over the Backups window, which stays as it is behind it.
void MainWindow::drawDeleteBackup()
{
    if (!confirmDelete_ || !backupList_.choice) return;
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(.5f,.5f));
    ImGui::SetNextWindowSize(theme::dp(460, 0), ImGuiCond_Always);
    if (!ImGui::BeginPopupModal("Delete backup", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        // The confirmation went away some other way; there is nothing to confirm any more.
        if (confirmShown_) {
            confirmShown_ = false;
            confirmDelete_ = false;
        }
        return;
    }
    confirmShown_ = true;
    // Esc belongs to the confirmation while it is up: it closes that and leaves the dialog under it as it is.
    if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {
        escapeUsed_ = true;
        confirmDelete_ = false;
        confirmShown_ = false;
        ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        return;
    }
    const auto entry = backupList_.entries[*backupList_.choice];
    dialog::title("Delete backup");
    const std::string named = entry.tag.empty() ? "" : "\"" + entry.tag + "\" ";
    ImGui::TextWrapped("Delete the backup %ssaved on %s? This cannot be undone.", named.c_str(), entry.timestamp.c_str());
    const int hit = dialog::footer({{"Back"}, {"Delete backup", false, true}});
    if (hit == 0) { confirmDelete_ = false; confirmShown_ = false; ImGui::CloseCurrentPopup(); }
    else if (hit == 1) {
        confirmDelete_ = false;
        confirmShown_ = false;
        ImGui::CloseCurrentPopup();
        try {
            backupList_.deleteChosen();
            openBackups(true);
        } catch (const std::exception& error) { dialogError_ = error.what(); }  // shown under the list
    }
    ImGui::EndPopup();
}
void MainWindow::cancelDialog()
{
    pending_ = Action::None;
    pendingProfile_.reset();
    finishDialog();
}
void MainWindow::finishDialog()
{
    dialog_ = Dialog::None;
    dialogError_.clear();
    ImGui::CloseCurrentPopup();
}
// Saves the profile on screen, with its edits, into the backups, so it can be loaded back and tagged there like any
// other. The tag is optional; if it is refused the backup is still saved and the message says so.
void MainWindow::saveBackup()
{
    try {
        const auto saved = backupList_.save(work_.keymap, work_.selected, saveTag_.data());
        work_.savedBytes = work_.keymap.toBytes();
        message_ = "Saved as backup " + saved.path.filename().string();
        if (!saved.tagError.empty()) message_ += ". The tag was not set: " + saved.tagError;
        const auto action = std::exchange(pending_, Action::None);
        finishDialog();
        perform(action);
    } catch (const std::exception& error) { dialogError_ = error.what(); }
}

void MainWindow::drawSave()
{
    // Which profile is being saved is named, since several can be waiting when the window is being closed.
    const std::string name = work_.selected ? "Profile " + std::to_string(*work_.selected + 1) : "The profile on screen";
    dialog::title(("Save " + name + " to backups").c_str());
    dialog::hint((name + " is saved with your edits, as a backup you can load back from Backups.").c_str());
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Tag (optional)");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-1);
    const bool entered = ImGui::InputText("##savetag", saveTag_.data(), saveTag_.size(), ImGuiInputTextFlags_EnterReturnsTrue);
    dialog::error(dialogError_);
    const int hit = dialog::footer({{"Cancel"}, {"Save", true}});
    if (hit == 0) cancelDialog();
    else if (hit == 1 || entered) saveBackup();
}

namespace {
std::string fileTime(const std::filesystem::file_time_type& time)
{
    const auto system = std::chrono::clock_cast<std::chrono::system_clock>(time);
    const std::time_t seconds = std::chrono::system_clock::to_time_t(system);
    std::tm local{};
    ::localtime_r(&seconds, &local);
    char text[32];
    std::strftime(text, sizeof text, "%Y-%m-%d %H:%M", &local);
    return text;
}

std::string fileSize(std::uintmax_t bytes)
{
    char text[32];
    if (bytes < 1024) std::snprintf(text, sizeof text, "%ju B", bytes);
    else std::snprintf(text, sizeof text, "%.1f KB", static_cast<double>(bytes) / 1024.0);
    return text;
}

void drawFolderIcon(ImDrawList* draw, ImVec2 topLeft, float height)
{
    const float w = height * 1.05f, h = height * .7f;
    const ImVec2 min(topLeft.x, topLeft.y + (height - h) / 2);
    const ImU32 color = ImGui::GetColorU32(ImGuiCol_TextDisabled);
    draw->AddRectFilled(min, ImVec2(min.x + w * .45f, min.y + h * .3f), color, 2.f);
    draw->AddRectFilled(ImVec2(min.x, min.y + h * .15f), ImVec2(min.x + w, min.y + h), color, 2.f);
}
}

// Lists the folder shown in the Import tab: folders and .toml files, folders first.
void MainWindow::refreshFiles()
{
    files_.clear();
    filesDir_ = directory_;
    filesAt_ = std::chrono::steady_clock::now();
    std::error_code error;
    std::filesystem::directory_iterator it(directory_, error), end;
    while (!error && it != end) {
        std::error_code ec;
        const bool isDirectory = it->is_directory(ec);
        const bool hidden = it->path().filename().string().starts_with('.');
        if (!ec && !hidden && (isDirectory || it->path().extension() == ".toml")) {
            FileEntry entry{it->path(), isDirectory, {}, {}};
            std::error_code timeError, sizeError;
            const auto time = it->last_write_time(timeError);
            if (!timeError) entry.modified = fileTime(time);
            if (!isDirectory) { const auto bytes = it->file_size(sizeError); if (!sizeError) entry.size = fileSize(bytes); }
            files_.push_back(std::move(entry));
        }
        it.increment(error);
    }
    filesNote_ = error ? error.message() : std::string();
    std::sort(files_.begin(), files_.end(), [](const auto& a, const auto& b) {
        return a.directory != b.directory ? a.directory > b.directory : a.path.filename() < b.path.filename();
    });
}

void MainWindow::drawImportTab(const float belowList)
{
    // Path bar: up button plus an editable folder; typing a .toml file path selects that file.
    if (shownDir_ != directory_) {
        std::snprintf(dirInput_.data(), dirInput_.size(), "%s", directory_.c_str());
        shownDir_ = directory_;
    }
    const auto goTo = [this](const std::filesystem::path& folder) {
        std::error_code ec;
        const auto canonical = std::filesystem::weakly_canonical(folder, ec);
        directory_ = ec ? folder : canonical;
        path_[0] = '\0';
        dialogError_.clear();
    };
    if (ImGui::ArrowButton("##up", ImGuiDir_Up)) goTo(directory_.parent_path().empty() ? std::filesystem::path("/") : directory_.parent_path());
    ImGui::SetItemTooltip("Parent folder");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-1);
    if (ImGui::InputText("##dir", dirInput_.data(), dirInput_.size(), ImGuiInputTextFlags_EnterReturnsTrue)) {
        std::error_code ec;
        std::filesystem::path entered(dirInput_.data());
        if (entered.is_relative()) entered = directory_ / entered;  // relative to the folder shown, not to where the program started
        if (std::filesystem::is_directory(entered, ec)) goTo(entered);
        else if (std::filesystem::is_regular_file(entered, ec)) {
            goTo(entered.parent_path());
            std::snprintf(path_.data(), path_.size(), "%s", (directory_ / entered.filename()).c_str());
        } else dialogError_ = "That folder is unavailable.";
    }

    if (filesDir_ != directory_ || std::chrono::steady_clock::now() - filesAt_ > std::chrono::seconds(1)) refreshFiles();
    const auto& entries = files_;

    const std::filesystem::path chosen(path_.data());
    // The list fills the tab down to what sits under it, an error line included, like the list of backups does.
    const auto& style = ImGui::GetStyle();
    const float errorHeight = dialogError_.empty() ? 0.f
        : ImGui::CalcTextSize(dialogError_.c_str(), nullptr, false, ImGui::GetContentRegionAvail().x).y + style.ItemSpacing.y;
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, theme::dp(8, 4));
    ImGui::BeginChild("Files", ImVec2(0, -(belowList + errorHeight)), ImGuiChildFlags_Borders);
    if (ImGui::BeginTable("files", 3, ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit)) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Modified", ImGuiTableColumnFlags_WidthFixed, theme::dp(130.f));
        ImGui::TableSetupColumn("Size", ImGuiTableColumnFlags_WidthFixed, theme::dp(70.f));
        ImGui::TableHeadersRow();
        const float iconWidth = ImGui::GetTextLineHeight() * 1.05f + theme::dp(8.f);
        for (std::size_t i=0; i<entries.size(); ++i) {
            const auto& entry = entries[i];
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::PushID(static_cast<int>(i));
            const ImVec2 iconPos = ImGui::GetCursorScreenPos();
            if (entry.directory) ImGui::Indent(iconWidth);  // room for the folder icon; a file's name starts at the edge
            const auto name = entry.path.filename().string();
            const bool picked = !entry.directory && chosen == entry.path;
            const bool activated = ImGui::Selectable(name.c_str(), picked,
                ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowDoubleClick);
            if (entry.directory) ImGui::Unindent(iconWidth);
            if (entry.directory) drawFolderIcon(ImGui::GetWindowDrawList(), iconPos, ImGui::GetTextLineHeight());
            ImGui::TableNextColumn();
            ImGui::TextDisabled("%s", entry.modified.c_str());
            ImGui::TableNextColumn();
            ImGui::TextDisabled("%s", entry.size.c_str());
            ImGui::PopID();
            if (!activated) continue;
            // Enter on a row does what a double click does, so folders can be opened and files imported from the keyboard.
            const bool enter = ImGui::IsKeyPressed(ImGuiKey_Enter) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter);
            const bool open = ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) || enter;
            if (entry.directory) { if (open) goTo(entry.path); continue; }
            dialogError_.clear();
            std::snprintf(path_.data(), path_.size(), "%s", entry.path.c_str());
            // Opening a file imports it at once, the same as the Import button below.
            if (open) importPath_ = entry.path;
        }
        if (entries.empty()) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextDisabled(filesNote_.empty() ? "No folders or .toml files here" : "Cannot list folder: %s", filesNote_.c_str());
        }
        ImGui::EndTable();
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();

    dialog::error(dialogError_);
    dialog::pinFooter();
    const bool ready = path_[0] != '\0' || !importPath_.empty();
    const int hit = dialog::footer({{"Import file", true, false, ready}}, {{"Close"}});
    if (hit == 1) { cancelDialog(); return; }
    if (hit != 0 && importPath_.empty()) return;
    const auto target = importPath_.empty() ? std::filesystem::path(path_.data()) : importPath_;
    importPath_.clear();
    requestImport(target);
}

// The keys the Apply would change on the listed profile: where it is, what the keyboard has now, what it gets.
void MainWindow::drawChanges()
{
    if (demo_ || bluetooth_) return;
    const auto& style = ImGui::GetStyle();
    const auto& preview = previews_[applyView_];
    const int number = applyView_ + 1;
    if (preview_.valid() || !preview.read) {
        ImGui::TextDisabled("Reading the keyboard's Profile %d...", number);
        return;
    }
    if (!preview.error.empty()) {
        ImGui::PushTextWrapPos(0.f);
        ImGui::TextDisabled("Could not read the keyboard to compare: %s", preview.error.c_str());
        ImGui::PopTextWrapPos();
        return;
    }
    if (preview.changes.empty()) {
        ImGui::TextDisabled("No key differs from the keyboard's Profile %d.", number);
        return;
    }
    ImGui::Text("Profile %d: %zu key%s will change", number, preview.changes.size(), preview.changes.size() == 1 ? "" : "s");
    // As tall as the list needs, up to ten rows, and never past the bottom of the window: a longer list scrolls in
    // the table. Under the table come the gap, an error line if there is one, and the footer's spacing, buttons and
    // the window's bottom padding.
    const float rowHeight = ImGui::GetTextLineHeight() + style.CellPadding.y * 2;
    const float error = dialogError_.empty() ? 0.f
        : ImGui::CalcTextSize(dialogError_.c_str(), nullptr, false, ImGui::GetContentRegionAvail().x).y + style.ItemSpacing.y;
    const float footer = style.ItemSpacing.y * 3 + error + ImGui::GetFrameHeight() + style.WindowPadding.y + theme::dp(2.f);
    const auto* viewport = ImGui::GetMainViewport();
    // The dialog stays centered and may be as tall as the window less a margin; the rest of that is for the table.
    const float room = viewport->WorkSize.y - theme::dp(40.f) - ImGui::GetCursorPosY() - footer;
    const float fitting = std::max(3.f, std::floor(room / rowHeight) - 1.f);  // one row is the header
    const float rows = std::min({static_cast<float>(preview.changes.size()), 10.f, fitting});
    if (!ImGui::BeginTable("ApplyChanges", 3, ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg | ImGuiTableFlags_Borders,
                           ImVec2(0, rowHeight * (rows + 1)))) return;
    ImGui::TableSetupColumn("Key", ImGuiTableColumnFlags_WidthStretch, 1.f);
    ImGui::TableSetupColumn("On the keyboard", ImGuiTableColumnFlags_WidthStretch, 1.f);
    ImGui::TableSetupColumn("After apply", ImGuiTableColumnFlags_WidthStretch, 1.f);
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableHeadersRow();
    for (const auto& change : preview.changes) {
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        ImGui::Text("%s  %s", layerNames[change.layer], keyName(change.slot).c_str());
        ImGui::TableSetColumnIndex(1);
        ImGui::TextDisabled("%s", hhkbs::keymap::ScanCodeCatalog::labelFor(change.before).c_str());
        ImGui::TableSetColumnIndex(2);
        ImGui::TextUnformatted(hhkbs::keymap::ScanCodeCatalog::labelFor(change.after).c_str());
    }
    ImGui::EndTable();
}

void MainWindow::drawDialog()
{
    if (dialog_ == Dialog::None) return;
    if (!ImGui::IsPopupOpen("HHKBS")) ImGui::OpenPopup("HHKBS");
    const auto* viewport = ImGui::GetMainViewport();
    // The Backups dialogs share one height, in lines of text so it follows the font, and never taller than the window;
    // every other dialog is as tall as its content.
    const bool fixedHeight = dialog_ == Dialog::Backups || dialog_ == Dialog::CleanBackups;
    const float backupsHeight = std::min(ImGui::GetFrameHeightWithSpacing() * 14.f, viewport->WorkSize.y - theme::dp(40.f));
    // The Apply dialog grows when the keyboard's answer brings the list of changes, so it is kept centered instead of
    // only when it appears; otherwise it would grow down and off the window.
    ImGui::SetNextWindowPos(viewport->GetCenter(), dialog_ == Dialog::Apply ? ImGuiCond_Always : ImGuiCond_Appearing, ImVec2(.5f,.5f));
    ImGui::SetNextWindowSize(ImVec2(theme::dp(620.f), fixedHeight ? backupsHeight : 0), ImGuiCond_Always);
    if (!ImGui::BeginPopupModal("HHKBS", nullptr, fixedHeight ? ImGuiWindowFlags_NoResize : ImGuiWindowFlags_AlwaysAutoResize)) return;
    // Every dialog draws its own title, error line and footer through dialog::.
    if (dialog_ == Dialog::Assign) {
        bool cancelled = false;
        if (const auto code = assignment_.draw(cancelled)) { work_.keymap.setScanCode(layer_, slot_, *code); finishDialog(); }
        else if (cancelled) cancelDialog();
    } else if (dialog_ == Dialog::Unsaved) {
        dialog::title("Unsaved keymap changes");
        const bool closing = pending_ == Action::Close;
        if (closing) ImGui::TextWrapped("Not saved: %s. Save the profile on screen to the backups before closing? "
                                        "Closing without saving loses every one of them.", work_.unsavedList().c_str());
        else ImGui::TextWrapped("Save the modified profile to the backups before continuing?");
        dialog::error(dialogError_);
        // Save first acts on the profile on screen; it says which one, since more than one can be waiting.
        const std::string saveLabel = work_.selected ? "Save Profile " + std::to_string(*work_.selected + 1) : "Save first";
        const int hit = dialog::footer({{"Cancel"}, {closing ? "Close without saving" : "Discard and continue"}, {saveLabel.c_str(), true}});
        if (hit == 0) cancelDialog();
        else if (hit == 1) {
            const auto action = std::exchange(pending_, Action::None);
            finishDialog();
            if (action == Action::Close) close_ = true;
            else perform(action);
        } else if (hit == 2) openSave();
    } else if (dialog_ == Dialog::Save) drawSave();
    else if (dialog_ == Dialog::Backups) drawBackups();
    else if (dialog_ == Dialog::CleanBackups) drawCleanBackups();
    else if (dialog_ == Dialog::BackupProfile) drawBackupProfile();
    else if (dialog_ == Dialog::Apply) {
        dialog::title("Apply to keyboard");
        const auto edited = work_.editedProfiles();
        bool anyPicked = false;
        if (edited.empty()) dialog::hint("No profile has changes to write.");
        else {
            dialog::hint("Profiles to write. Each one is written with its own work.");
            if (!previewDone_ && !preview_.valid()) beginPreview();
            for (const auto profile : edited) {
                ImGui::PushID(profile);
                ImGui::Checkbox("##pick", &applyPick_[profile]);
                ImGui::SameLine();
                std::string label = "Profile " + std::to_string(profile + 1);
                const auto& preview = previews_[profile];
                if (preview.read && preview.error.empty())
                    label += "   " + std::to_string(preview.changes.size()) + (preview.changes.size() == 1 ? " key" : " keys");
                // The count arrives later and changes the text; the ID after ### stays, so the row keeps its focus.
                if (ImGui::Selectable((label + "###profile").c_str(), applyView_ == profile)) applyView_ = profile;
                ImGui::PopID();
                anyPicked = anyPicked || applyPick_[profile];
            }
            ImGui::TextWrapped("The keyboard's current content of each is saved as a backup first, and the result is read back to verify it. "
                               "The keyboard returns to the profile it was on afterwards. "
                               "Do not unplug the keyboard while writing.");
            drawChanges();
        }
        dialog::error(dialogError_);
        const int hit = dialog::footer({{"Cancel"}, {"Apply", true, false, anyPicked && !busy()}});
        if (hit == 0) cancelDialog();
        else if (hit == 1) { finishDialog(); beginApply(); }
    } else if (dialog_ == Dialog::Defaults) {
        dialog::title("Load default keymap");
        const Keymap defaults(KeyboardLayout::usWindowsFactoryProfile());
        if (work_.loaded) {
            const auto changes = hhkbs::keymap::diffProfiles(work_.keymap.layers(), defaults.layers()).size();
            ImGui::TextWrapped("Replace the keys of the profile on screen with the built-in US default keymap? "
                               "%zu key%s change, and your edits to this profile are lost. "
                               "The keyboard is not changed; it is written only when you apply it.", changes, changes == 1 ? "" : "s");
        } else ImGui::TextWrapped("Load the built-in US default keymap into the editor? "
                                  "The keyboard is not changed; it is written only when you apply it.");
        dialog::error(dialogError_);
        const int hit = dialog::footer({{"Back"}, {"Load default keymap", true}});
        if (hit == 0) dialog_ = Dialog::Backups;
        else if (hit == 1) {
            // With nothing on screen yet the defaults become the profile on screen, like a file or a backup would.
            if (work_.loaded) {
                // The keys change but what they are compared with does not, so the marks show what differs from the keyboard.
                for (std::size_t layer=0; layer<Keymap::layerCount; ++layer)
                    for (std::size_t slot=0; slot<Keymap::keysPerLayer; ++slot)
                        work_.keymap.setScanCode(layer, slot, defaults.scanCode(layer,slot));
                work_.savedBytes = work_.keymap.toBytes();  // the built-in keymap is not something that can be lost
            } else {
                work_.loadContent(defaults, "Default keymap");
                status_ = "Loaded default keymap";
                message_.clear();
            }
            finishDialog();
        }
    }
    if (ImGui::IsKeyPressed(ImGuiKey_Escape) && !escapeUsed_) cancelDialog();
    escapeUsed_ = false;
    ImGui::EndPopup();
}

namespace {
constexpr float kPi = 3.14159265f;

// A circular arrow: a three-quarter arc with a head at its end.
void drawRefreshIcon(ImDrawList* draw, ImVec2 min, ImVec2 max, ImU32 color)
{
    const ImVec2 center((min.x + max.x) / 2, (min.y + max.y) / 2);
    const float r = (max.x - min.x) * .19f;
    const float start = -kPi * .35f, end = kPi * 1.35f;
    draw->PathArcTo(center, r, start, end);
    draw->PathStroke(color, 0, 1.6f);
    const ImVec2 tip(center.x + std::cos(end) * r, center.y + std::sin(end) * r);
    const ImVec2 along(-std::sin(end), std::cos(end)), across(std::cos(end), std::sin(end));
    const float head = r * .7f;
    draw->AddTriangleFilled(ImVec2(tip.x + along.x * head, tip.y + along.y * head),
                            ImVec2(tip.x + across.x * head * .8f, tip.y + across.y * head * .8f),
                            ImVec2(tip.x - across.x * head * .8f, tip.y - across.y * head * .8f), color);
}

// Auto = half-filled disc, Light = sun, Dark = crescent moon.
void drawThemeIcon(ImDrawList* draw, ImVec2 min, ImVec2 max, theme::Mode mode)
{
    const ImVec2 center((min.x + max.x) / 2, (min.y + max.y) / 2);
    const float r = (max.x - min.x) * .2f;
    const ImU32 color = ImGui::GetColorU32(ImGuiCol_Text);
    if (mode == theme::Mode::Auto) {
        draw->AddCircle(center, r, color, 0, 1.6f);
        draw->PathArcTo(center, r, -kPi / 2, kPi / 2);
        draw->PathFillConvex(color);
    } else if (mode == theme::Mode::Light) {
        draw->AddCircleFilled(center, r * .7f, color);
        for (int i = 0; i < 8; ++i) {
            const float a = i * kPi / 4;
            const ImVec2 dir(std::cos(a), std::sin(a));
            draw->AddLine(ImVec2(center.x + dir.x * r * 1.15f, center.y + dir.y * r * 1.15f),
                          ImVec2(center.x + dir.x * r * 1.6f, center.y + dir.y * r * 1.6f), color, 1.6f);
        }
    } else {
        draw->AddCircleFilled(center, r * 1.1f, color);
        draw->AddCircleFilled(ImVec2(center.x + r * .6f, center.y - r * .5f), r * .95f,
                              ImGui::GetColorU32(ImGui::IsItemActive() ? ImGuiCol_ButtonActive :
                                                 ImGui::IsItemHovered() ? ImGuiCol_ButtonHovered : ImGuiCol_Button));
    }
}
}

void MainWindow::draw()
{
    pollDrop();
    pollClose();
    pollScan();
    pollApply();
    pollPreview();
    pollPadChange();
    pollConnection();
    const bool busy = this->busy();
    auto* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(viewport->WorkPos);
    ImGui::SetNextWindowSize(viewport->WorkSize);
    ImGui::Begin("HHKBS workspace", nullptr, ImGuiWindowFlags_NoDecoration |
                 ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
    // Title, subtitle and status share one line, with the smaller text sitting on the title's baseline.
    const float titleTop = ImGui::GetCursorPosY();
    ImGui::SetWindowFontScale(1.7f);
    ImGui::TextUnformatted("HHKBS");
    ImGui::SetWindowFontScale(1.f);
    const float smallTop = titleTop + ImGui::GetItemRectSize().y - ImGui::GetTextLineHeight() - theme::dp(3.f);
    ImGui::SameLine(0, theme::dp(16.f));
    ImGui::SetCursorPosY(smallTop);
    ImGui::TextDisabled("HHKB Studio Keymap Editor for Linux");
    ImGui::SameLine();
    ImGui::SetCursorPosY(smallTop);
    ImGui::Text("  /  %s", status_.c_str());
    // Cycles Auto (follow the desktop) -> Light -> Dark; the icon shows the current mode.
    const float themeSize = ImGui::GetFrameHeight();
    ImGui::SameLine(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - themeSize);
    ImGui::SetCursorPosY(titleTop);
    if (ImGui::Button("##theme", ImVec2(themeSize, themeSize))) theme::setMode(theme::nextMode(theme::mode()));
    drawThemeIcon(ImGui::GetWindowDrawList(), ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), theme::mode());
    ImGui::SetItemTooltip("Theme: %s (click to change)", theme::modeName(theme::mode()));
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();
    ImGui::BeginDisabled(!work_.loaded || busy);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Layer");
    for (std::size_t i=0; i<4; ++i) {
        ImGui::SameLine();
        const bool selected = i == layer_;
        if (selected) ImGui::PushStyleColor(ImGuiCol_Button, theme::palette().selected);
        if (ImGui::Button(layerNames[i], theme::dp(76, 32))) layer_ = i;
        if (selected) ImGui::PopStyleColor();
    }
    ImGui::EndDisabled();
    // Profiles are right-aligned; wrap below the layers when the window is too narrow.
    const float spacing = ImGui::GetStyle().ItemSpacing.x;
    const float refreshWidth = theme::dp(32.f);
    const float profilesWidth = refreshWidth + spacing + ImGui::CalcTextSize("Keyboard profile").x + 4*(theme::dp(96.f) + spacing);
    const float profilesX = ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - profilesWidth;
    const float layersEnd = ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x;
    const bool sideBySide = profilesX >= layersEnd + theme::dp(36.f);
    if (sideBySide) ImGui::SameLine(profilesX);
    else ImGui::Spacing();
    ImGui::BeginDisabled(demo_ || busy);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Keyboard profile");
    const auto editedProfiles = work_.editedProfiles();
    for (std::uint16_t i=0; i<4; ++i) {
        ImGui::SameLine();
        const bool selected = work_.selected && *work_.selected == i;
        if (selected) ImGui::PushStyleColor(ImGuiCol_Button, theme::palette().selected);
        const auto label = "Profile " + std::to_string(i+1);
        // Over Bluetooth only the profile the keyboard is on can be read; one already read can still be shown.
        const bool usbOnly = bluetooth_ && !selected && !work_.stashed[i];
        ImGui::BeginDisabled(usbOnly);
        if (ImGui::Button(label.c_str(), theme::dp(96, 32))) selectProfile(i);
        ImGui::EndDisabled();
        // A dot marks a profile whose work differs from what the keyboard holds.
        if (std::find(editedProfiles.begin(), editedProfiles.end(), i) != editedProfiles.end())
            ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(ImGui::GetItemRectMax().x - theme::dp(9.f), ImGui::GetItemRectMin().y + theme::dp(9.f)),
                                                        theme::dp(3.f), theme::palette().keyBorderChanged);
        if (usbOnly) ImGui::SetItemTooltip("Other profiles can be read over USB");
        if (selected) ImGui::PopStyleColor();
    }
    // Reads from the keyboard again; it replaces the editor content, so unsaved edits are confirmed first.
    ImGui::SameLine();
    if (ImGui::Button("##refresh", ImVec2(refreshWidth, theme::dp(32.f)))) request(Action::Read);
    drawRefreshIcon(ImGui::GetWindowDrawList(), ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), ImGui::GetColorU32(ImGuiCol_Text));
    ImGui::SetItemTooltip("Read again from the keyboard: the profile it is on, or this one if edits are discarded");
    ImGui::EndDisabled();
    const std::string caption = work_.summary + (work_.unsaved() ? (work_.summary.empty() ? "Unsaved changes" : "  /  Unsaved changes") : "");
    const auto& style = ImGui::GetStyle();
    // Reserve exactly what is drawn under the keyboard: the button row. Messages live inside the keyboard frame.
    const float below = style.ItemSpacing.y + ImGui::GetFrameHeight();
    const float boardHeight = std::max(theme::dp(320.f), ImGui::GetContentRegionAvail().y - below - theme::dp(2.f));
    std::array<std::optional<bool>, 4> padStates{};
    for (std::size_t pad = 0; pad < padStates.size(); ++pad) {
        const auto state = pads_.state(pad);
        if (state != hhkbs::device::PadMonitor::State::Unknown) padStates[pad] = state == hhkbs::device::PadMonitor::State::On;
    }
    ImGui::BeginDisabled(busy);
    if (work_.loaded) {
        std::optional<std::size_t> padToggled;
        const auto slot = drawKeyboard(work_.keymap, layer_, boardHeight, padStates, padToggled, caption,
                                       message_.empty() && demo_ ? "Demo mode: nothing is written." : message_, message_.empty());
        if (padToggled) beginPadChange(*padToggled, !padStates[*padToggled].value_or(true));
        if (slot) {
            slot_ = *slot;
            assignment_.reset(work_.keymap.scanCode(layer_,slot_), keyName(slot_) + " (" + layerNames[layer_] + ")");
            dialog_ = Dialog::Assign;
        }
    } else {
        ImGui::BeginChild("No profile", ImVec2(0,boardHeight), ImGuiChildFlags_Borders);
        ImGui::TextWrapped("%s", busy ? "Looking for an HHKB Studio..." : "Connect a keyboard, or drop a .toml profile on the window, to begin.");
        if (!message_.empty()) ImGui::TextWrapped("%s", message_.c_str());
        ImGui::EndChild();
    }
    // Left: what is done with the profile on screen. Right, alone: the one action that writes to the keyboard.
    ImGui::BeginDisabled(!work_.loaded);
    if (ImGui::Button("Save")) openSave();
    ImGui::SetItemTooltip("Save the profile on screen, with your edits, to the backups");
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Backups")) openBackups();
    ImGui::SameLine();
    ImGui::BeginDisabled(!work_.loaded || !work_.keymap.isModified());
    if (ImGui::Button("Discard changes")) request(Action::Discard);
    ImGui::SetItemTooltip("Put the profile on screen back to what the keyboard holds");
    ImGui::EndDisabled();
    ImGui::EndDisabled();

    const auto buttonWidth = [&](const char* label) { return ImGui::CalcTextSize(label).x + style.FramePadding.x * 2; };
    const float rightX = ImGui::GetWindowWidth() - style.WindowPadding.x - buttonWidth("Apply to keyboard");
    if (rightX >= ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x + theme::dp(36.f)) ImGui::SameLine(rightX);
    else ImGui::SameLine();
    dialog::pushAccent();
    const bool nothingToApply = editedProfiles.empty();
    ImGui::BeginDisabled(!work_.loaded || demo_ || busy || bluetooth_ || nothingToApply);
    if (ImGui::Button("Apply to keyboard")) openApply();
    ImGui::EndDisabled();
    if (bluetooth_) ImGui::SetItemTooltip("Applying needs a USB connection");
    // Content from a file, a backup or the defaults has no profile to go to until one is read from the keyboard.
    else if (nothingToApply && work_.loaded && !demo_ && !work_.selected)
        ImGui::SetItemTooltip("Read a profile from the keyboard first; the content on screen is written there");
    else if (nothingToApply && work_.loaded && !demo_) ImGui::SetItemTooltip("No profile has changes to write");
    dialog::popAccent();
    drawDialog();
    ImGui::End();
}
