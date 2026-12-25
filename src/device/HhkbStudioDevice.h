#pragma once

#include "device/HhkbProtocol.h"
#include "device/Transport.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace hhkbs::device {

struct KeyboardInformation {
    std::string productName;
    std::string modelName;
    std::string serialNumber;
    std::string keyboardLayout;
    std::string bootLoaderVersion;
    std::string firmwareVersion;
    std::uint8_t dipSwitches{};
    std::uint16_t currentProfile{};
};

class HhkbStudioDevice final {
public:
    explicit HhkbStudioDevice(Transport& transport);

    [[nodiscard]] std::string readProductName();
    [[nodiscard]] std::string readSerialNumber();
    [[nodiscard]] KeyboardInformation readInformation();
    [[nodiscard]] std::vector<std::uint8_t> readCurrentProfile();

    [[nodiscard]] std::uint16_t activeProfile();

    // Reads profile 0-3 whether or not it is the active one, and leaves the
    // keyboard on the profile that was active before.
    [[nodiscard]] std::vector<std::uint8_t> readProfile(std::uint16_t profile);

    // Runs `action` while `profile` (0-3) is active, then returns the keyboard to
    // the profile that was active before, even when `action` throws. If the
    // keyboard cannot be returned, the thrown error says so.
    void runOnProfile(std::uint16_t profile, const std::function<void()>& action);

    // Makes `profile` (0-3) the active profile, then confirms both answers and a
    // fresh read of the active profile agree.
    void switchProfile(std::uint16_t profile);

    // Whether gesture pad 0-3 (left side, front left, front right, right side) is switched on.
    [[nodiscard]] bool padState(std::size_t pad);

    // Switches a gesture pad on or off, then reads the state back to confirm it took effect.
    void setPadState(std::size_t pad, bool on);

    // Throws unless this is the HHKB Studio with serial number expectedSerial (which must not be empty) and its
    // current profile is expectedProfile.
    void requireTarget(std::uint16_t expectedProfile, const std::string& expectedSerial);

    // Writes `target`, which has to be the current profile, reads it back and compares. If the write fails
    // or the read-back differs, `backup` is written back on a best-effort basis
    // before the error is thrown. Nothing is written once the keyboard is on
    // another profile than `target`.
    void writeCurrentProfile(
        const std::vector<std::uint8_t>& profile,
        const std::vector<std::uint8_t>& backup,
        std::uint16_t target);

private:
    [[nodiscard]] Report readProperty(protocol::Property property);
    [[nodiscard]] std::vector<std::uint8_t> readData(
        std::uint16_t start,
        std::uint16_t length);
    // Writes `data` while `profile` is active, and stops when it is not.
    void writeData(std::uint16_t start, const std::vector<std::uint8_t>& data, std::uint16_t profile);
    [[nodiscard]] bool tryActivate(std::uint16_t profile);
    [[nodiscard]] bool tryRestore(const std::vector<std::uint8_t>& backup, std::uint16_t profile);

    Transport& transport_;
};

}  // namespace hhkbs::device
