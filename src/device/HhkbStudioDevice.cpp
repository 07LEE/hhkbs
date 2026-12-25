#include "device/HhkbStudioDevice.h"

#include "device/DeviceError.h"
#include "keymap/Keymap.h"

#include <algorithm>
#include <exception>
#include <limits>
#include <stdexcept>

namespace hhkbs::device {

HhkbStudioDevice::HhkbStudioDevice(Transport& transport)
    : transport_(transport)
{
}

std::string HhkbStudioDevice::readProductName()
{
    return protocol::decodeText(readProperty(protocol::Property::ProductName));
}

std::string HhkbStudioDevice::readSerialNumber()
{
    return protocol::decodeText(readProperty(protocol::Property::SerialNumber));
}

KeyboardInformation HhkbStudioDevice::readInformation()
{
    const auto textProperty = [this](const protocol::Property property) {
        return protocol::decodeText(readProperty(property));
    };

    KeyboardInformation information{
        .productName = textProperty(protocol::Property::ProductName),
        .modelName = textProperty(protocol::Property::ModelName),
        .serialNumber = textProperty(protocol::Property::SerialNumber),
        .keyboardLayout = textProperty(protocol::Property::KeyboardLayout),
        .bootLoaderVersion = textProperty(protocol::Property::BootLoaderVersion),
        .firmwareVersion = textProperty(protocol::Property::FirmwareVersion),
    };

    information.dipSwitches = protocol::decodeBitBytes(
        readProperty(protocol::Property::DipSwitches),
        protocol::textPayloadOffset,
        6);
    information.currentProfile = activeProfile();
    return information;
}

std::vector<std::uint8_t> HhkbStudioDevice::readCurrentProfile()
{
    static_assert(
        keymap::Keymap::profileByteCount <= std::numeric_limits<std::uint16_t>::max());
    return readData(
        0,
        static_cast<std::uint16_t>(keymap::Keymap::profileByteCount));
}

std::uint16_t HhkbStudioDevice::activeProfile()
{
    const auto response = readProperty(protocol::Property::CurrentProfile);
    if (!transport_.isBluetooth()) {
        const auto profile = protocol::decodeBigEndian16(response, protocol::textPayloadOffset);
        if (profile >= protocol::profileCount) {
            throw DeviceError(
                DeviceErrorCode::Protocol,
                "HHKB Studio reported an unexpected profile");
        }
        return profile;
    }
    // Over Bluetooth: 02 11 01 <x> <profile>, the profile counted from 0 as over USB. <x> was 01 on the first
    // Bluetooth slot (USB has 00); it is not used here.
    const auto profile = response[protocol::textPayloadOffset + 1];
    if (profile >= protocol::profileCount) {
        throw DeviceError(
            DeviceErrorCode::Protocol,
            "HHKB Studio reported an unexpected profile over Bluetooth");
    }
    return profile;
}

std::vector<std::uint8_t> HhkbStudioDevice::readProfile(const std::uint16_t profile)
{
    std::vector<std::uint8_t> data;
    runOnProfile(profile, [&] { data = readCurrentProfile(); });
    return data;
}

void HhkbStudioDevice::runOnProfile(
    const std::uint16_t profile,
    const std::function<void()>& action)
{
    if (profile >= protocol::profileCount) {
        throw std::invalid_argument("HHKB profile number must be between 0 and 3");
    }

    const auto original = activeProfile();
    if (original == profile) {
        action();
        return;
    }

    const auto returnNote = [original](const std::string& reason) {
        return reason + " The keyboard could not be returned to profile "
            + std::to_string(original + 1) + ".";
    };

    try {
        switchProfile(profile);
        action();
    } catch (const std::exception& error) {
        if (tryActivate(original)) {
            throw;
        }
        throw DeviceError(DeviceErrorCode::InputOutput, returnNote(error.what()));
    }

    try {
        switchProfile(original);
    } catch (const std::exception& error) {
        throw DeviceError(DeviceErrorCode::InputOutput, returnNote(error.what()));
    }
}

bool HhkbStudioDevice::tryActivate(const std::uint16_t profile)
{
    try {
        if (activeProfile() != profile) {
            switchProfile(profile);
        }
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

bool HhkbStudioDevice::padState(const std::size_t pad)
{
    const auto change = protocol::decodePadNotification(
        transport_.exchange(protocol::encodePadStateRequest(pad)));
    if (!change || change->pad != pad) {
        throw DeviceError(
            DeviceErrorCode::Protocol,
            "HHKB Studio answered a gesture pad request unexpectedly");
    }
    return change->on;
}

void HhkbStudioDevice::setPadState(const std::size_t pad, const bool on)
{
    const auto response = transport_.exchange(protocol::encodePadStateWrite(pad, on));
    const bool acknowledged = response[0] == 0x03 && response[1] == 0x11 && response[2] == 0x05
        && response[3] == 0x01 && response[4] == pad && (response[5] != 0) == on;
    if (!acknowledged) {
        throw DeviceError(
            DeviceErrorCode::Protocol,
            "HHKB Studio did not acknowledge the gesture pad change");
    }
    if (padState(pad) != on) {
        throw DeviceError(
            DeviceErrorCode::Protocol,
            "HHKB Studio did not keep the gesture pad change");
    }
}

void HhkbStudioDevice::switchProfile(const std::uint16_t profile)
{
    if (transport_.isBluetooth()) {
        throw DeviceError(
            DeviceErrorCode::Protocol,
            "Switching profiles needs a USB connection");
    }
    const auto responses = transport_.exchange(
        protocol::encodeProfileSwitchRequest(profile),
        protocol::profileSwitchResponseCount);
    if (responses.size() != protocol::profileSwitchResponseCount) {
        throw DeviceError(
            DeviceErrorCode::Protocol,
            "HHKB Studio answered a profile switch with an unexpected number of reports");
    }
    for (const auto& response : responses) {
        if (protocol::decodeBigEndian16(response, protocol::textPayloadOffset) != profile) {
            throw DeviceError(
                DeviceErrorCode::Protocol,
                "HHKB Studio did not confirm the requested profile");
        }
    }

    if (activeProfile() != profile) {
        throw DeviceError(
            DeviceErrorCode::Protocol,
            "HHKB Studio is not on the requested profile after switching");
    }
}

void HhkbStudioDevice::requireTarget(const std::uint16_t expectedProfile, const std::string& expectedSerial)
{
    if (readProductName() != "HHKB-Studio") {
        throw DeviceError(
            DeviceErrorCode::Protocol,
            "The connected device is not an HHKB Studio");
    }
    if (expectedSerial.empty() ||
        readSerialNumber() != expectedSerial) {
        throw DeviceError(
            DeviceErrorCode::Protocol,
            "The connected keyboard is not the one that was read. "
            "Read from the keyboard again before applying.");
    }
    if (activeProfile() != expectedProfile) {
        throw DeviceError(
            DeviceErrorCode::Protocol,
            "The keyboard's active profile changed since it was read. "
            "Read from the keyboard again before applying.");
    }
}

void HhkbStudioDevice::writeCurrentProfile(
    const std::vector<std::uint8_t>& profile,
    const std::vector<std::uint8_t>& backup,
    const std::uint16_t target)
{
    if (profile.size() != keymap::Keymap::profileByteCount
        || backup.size() != keymap::Keymap::profileByteCount) {
        throw DeviceError(
            DeviceErrorCode::Protocol,
            "Profile data has an unexpected length");
    }

    // The keyboard can be switched with its own keys at any time. What is sent, and what is put back after a failure,
    // is meant for `target`, the profile the backup was taken from. That is checked here and before every chunk; a
    // switch between a check and its chunk cannot be ruled out and would put that one chunk into the other profile.
    if (const auto active = activeProfile(); active != target) {
        throw DeviceError(
            DeviceErrorCode::Protocol,
            "The keyboard was switched to profile " + std::to_string(active + 1)
                + " before profile " + std::to_string(target + 1) + " was written. Nothing was written.");
    }
    try {
        writeData(0, profile, target);
    } catch (const std::exception& error) {
        const bool restored = tryRestore(backup, target);
        throw DeviceError(
            DeviceErrorCode::InputOutput,
            std::string("Writing the profile failed: ") + error.what()
                + (restored
                       ? " The previous profile was restored."
                       : " The previous profile could not be restored; "
                         "apply the saved backup to recover."));
    }

    // Reading it back can fail like writing it can; either way the keyboard may hold what was just written.
    std::vector<std::uint8_t> readBack;
    try {
        readBack = readCurrentProfile();
    } catch (const std::exception& error) {
        const bool restored = tryRestore(backup, target);
        throw DeviceError(
            DeviceErrorCode::InputOutput,
            std::string("The written profile could not be checked: ") + error.what()
                + (restored
                       ? " The previous profile was restored."
                       : " The previous profile could not be restored; "
                         "apply the saved backup to recover."));
    }
    if (readBack != profile) {
        const bool restored = tryRestore(backup, target);
        throw DeviceError(
            DeviceErrorCode::Protocol,
            std::string("The keyboard did not keep the written profile. ")
                + (restored
                       ? "The previous profile was restored."
                       : "The previous profile could not be restored; "
                         "apply the saved backup to recover."));
    }
}

bool HhkbStudioDevice::tryRestore(const std::vector<std::uint8_t>& backup, const std::uint16_t profile)
{
    try {
        // On another profile the backup would replace that profile's content, of which no copy was kept.
        if (activeProfile() != profile) return false;
        writeData(0, backup, profile);
        return readCurrentProfile() == backup;
    } catch (const std::exception&) {
        return false;
    }
}

void HhkbStudioDevice::writeData(
    const std::uint16_t start,
    const std::vector<std::uint8_t>& data,
    const std::uint16_t profile)
{
    for (std::size_t offset = 0; offset < data.size();
         offset += protocol::maximumDataPayload) {
        if (const auto active = activeProfile(); active != profile) {
            throw DeviceError(
                DeviceErrorCode::Protocol,
                "The keyboard was switched to profile " + std::to_string(active + 1)
                    + " while profile " + std::to_string(profile + 1) + " was being written.");
        }
        const auto count = std::min<std::size_t>(
            protocol::maximumDataPayload,
            data.size() - offset);
        const std::vector<std::uint8_t> chunk(
            data.begin() + static_cast<std::ptrdiff_t>(offset),
            data.begin() + static_cast<std::ptrdiff_t>(offset + count));
        // The response layout is not documented, so success is judged by the
        // read-back comparison rather than by the acknowledgement.
        static_cast<void>(transport_.exchange(protocol::encodeDataWriteRequest(
            static_cast<std::uint16_t>(start + offset),
            chunk)));
    }
}

Report HhkbStudioDevice::readProperty(const protocol::Property property)
{
    return transport_.exchange(protocol::encodePropertyRequest(property));
}

std::vector<std::uint8_t> HhkbStudioDevice::readData(
    const std::uint16_t start,
    const std::uint16_t length)
{
    std::vector<std::uint8_t> data;
    data.reserve(length);

    // The keyboard can be switched with its own keys while it is read, which would mix two profiles into one.
    const auto profile = activeProfile();
    std::uint16_t offset = 0;
    while (offset < length) {
        const auto blockSize = static_cast<std::uint8_t>(
            std::min<std::uint16_t>(
                protocol::maximumDataPayload,
                length - offset));
        const auto address = static_cast<std::uint16_t>(start + offset);
        const auto response = transport_.exchange(
            protocol::encodeDataReadRequest(address, blockSize));
        auto block = protocol::decodeBytes(
            response,
            protocol::dataPayloadOffset,
            blockSize);
        data.insert(data.end(), block.begin(), block.end());
        if (const auto active = activeProfile(); active != profile) {
            throw DeviceError(
                DeviceErrorCode::Protocol,
                "The keyboard was switched to profile " + std::to_string(active + 1)
                    + " while profile " + std::to_string(profile + 1) + " was being read.");
        }
        offset = static_cast<std::uint16_t>(offset + blockSize);
    }

    if (data.size() != length) {
        throw DeviceError(
            DeviceErrorCode::Protocol,
            "HHKB Studio returned an unexpected profile length");
    }
    return data;
}

}  // namespace hhkbs::device
