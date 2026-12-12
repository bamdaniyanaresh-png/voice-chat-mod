// Proximity voice chat for LeviLauncher Android.
// Mic (AAudio) -> Opus -> UDP relay -> Opus -> per-speaker volume -> mix -> speaker (AAudio).
// The server decides who is close enough to be heard (using the positions the clients send)
// and tells each listener how loud every speaker is.

#include <aaudio/AAudio.h>
#include <android/log.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <opus.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include <pl/Mod.hpp>
#include <pl/ModMenu.hpp>

#include "GameBridge.hpp"
#include "PingSound.hpp"

#ifndef VC_SERVER_HOST
#define VC_SERVER_HOST "127.0.0.1"
#endif
#ifndef VC_SERVER_PORT
#define VC_SERVER_PORT 24454
#endif

namespace {

constexpr const char *kTag = "VoiceChat";
constexpr const char *kModuleId = "voice_chat.main";
constexpr const char *kMicButtonId = "voice_chat.mic_button";
constexpr const char *kDeafenButtonId = "voice_chat.deafen_button";
constexpr const char *kVolumeKey = "volume";
constexpr const char *kRoomKey = "room";
constexpr const char *kPinKey = "pin";
constexpr const char *kTestModeKey = "test_mode";
constexpr const char *kTestXKey = "test_x";
constexpr const char *kTestZKey = "test_z";
constexpr int kMaxTrackedPeers = 6;

// Button icons: vanilla Minecraft style pixel icons (PNG, nearest-neighbour upscaled so they stay sharp).
constexpr unsigned char kMicPng[] = {
    0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D,
    0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0xFA, 0x00, 0x00, 0x01, 0x04,
    0x08, 0x06, 0x00, 0x00, 0x00, 0x01, 0x03, 0x29, 0xE0, 0x00, 0x00, 0x03,
    0x30, 0x49, 0x44, 0x41, 0x54, 0x78, 0xDA, 0xED, 0xDD, 0x31, 0x4E, 0x02,
    0x51, 0x14, 0x86, 0xD1, 0x7F, 0x0C, 0xFB, 0x00, 0xB6, 0x62, 0x62, 0xDC,
    0x8A, 0x05, 0x0D, 0x21, 0x61, 0x11, 0x24, 0x84, 0x86, 0xC2, 0xAD, 0x18,
    0x13, 0xF7, 0xA1, 0x16, 0xC0, 0x4A, 0xB0, 0xB6, 0x7B, 0x71, 0x46, 0x78,
    0xF3, 0xE6, 0x9C, 0x1A, 0x95, 0x3C, 0xF8, 0x72, 0x27, 0xE6, 0x32, 0x74,
    0x29, 0x77, 0x0D, 0x50, 0x9B, 0xAE, 0xE4, 0x41, 0x0F, 0xCE, 0x09, 0xDA,
    0x27, 0x74, 0x10, 0x3A, 0x20, 0x74, 0x40, 0xE8, 0x80, 0xD0, 0x01, 0xA1,
    0x03, 0x42, 0x07, 0x84, 0x0E, 0xE4, 0xD7, 0x56, 0xCD, 0xA0, 0x1B, 0x6F,
    0xAB, 0x97, 0x95, 0x53, 0x85, 0x9E, 0x8E, 0xAF, 0x47, 0x13, 0x1D, 0x10,
    0x3A, 0x20, 0x74, 0x10, 0x3A, 0x20, 0x74, 0x40, 0xE8, 0x80, 0xD0, 0x01,
    0xA1, 0x03, 0x42, 0x07, 0xF2, 0xDF, 0x9B, 0x71, 0x36, 0xDE, 0x20, 0xA3,
    0xDD, 0xA0, 0x33, 0xD1, 0xC1, 0xA5, 0x3B, 0x20, 0x74, 0x40, 0xE8, 0x80,
    0xD0, 0x01, 0xA1, 0x03, 0x42, 0x07, 0x84, 0x0E, 0x08, 0x1D, 0x26, 0x65,
    0x56, 0xFB, 0x13, 0x5C, 0x2C, 0xE7, 0x5E, 0x25, 0xAA, 0x77, 0x3E, 0x5D,
    0x4C, 0x74, 0x40, 0xE8, 0x80, 0xD0, 0x01, 0xA1, 0x03, 0x42, 0x07, 0x84,
    0x0E, 0x42, 0x07, 0x84, 0x0E, 0x08, 0x1D, 0xC8, 0xD4, 0x37, 0xE3, 0x6C,
    0xBC, 0xD1, 0x92, 0xD2, 0xF7, 0xF3, 0xBD, 0x36, 0xE8, 0x4C, 0x74, 0x70,
    0xE9, 0x0E, 0x08, 0x1D, 0x10, 0x3A, 0x20, 0x74, 0x40, 0xE8, 0x80, 0xD0,
    0x01, 0xA1, 0x03, 0x42, 0x07, 0xA1, 0x03, 0x42, 0x07, 0x84, 0x0E, 0x08,
    0x1D, 0x10, 0x3A, 0x20, 0x74, 0x40, 0xE8, 0x80, 0xD0, 0x41, 0xE8, 0x80,
    0xD0, 0x81, 0xB8, 0x67, 0x1C, 0x37, 0xB5, 0xDB, 0x1F, 0xEE, 0xF2, 0x77,
    0xB7, 0x9B, 0xB5, 0xC3, 0x37, 0xD1, 0x01, 0xA1, 0x03, 0x42, 0x07, 0x84,
    0x0E, 0x08, 0x1D, 0x10, 0x3A, 0x08, 0x1D, 0x10, 0x3A, 0x20, 0x74, 0x20,
    0x36, 0xE3, 0x48, 0xF5, 0x1B, 0x6F, 0x43, 0x3F, 0x3F, 0x1B, 0x74, 0x26,
    0x3A, 0x20, 0x74, 0x40, 0xE8, 0x80, 0xD0, 0x01, 0xA1, 0x83, 0xD0, 0x01,
    0xA1, 0x03, 0x42, 0x07, 0x84, 0x0E, 0x08, 0x1D, 0x10, 0x3A, 0x20, 0x74,
    0x40, 0xE8, 0x20, 0x74, 0x40, 0xE8, 0x80, 0xD0, 0x01, 0xA1, 0x03, 0x42,
    0x07, 0x84, 0x0E, 0x08, 0x1D, 0x10, 0x3A, 0x20, 0x74, 0x10, 0x3A, 0x20,
    0x74, 0x40, 0xE8, 0x80, 0xD0, 0x01, 0xA1, 0x03, 0x42, 0x07, 0x84, 0x0E,
    0x08, 0x1D, 0x84, 0x0E, 0x08, 0x1D, 0x10, 0x3A, 0x20, 0x74, 0x40, 0xE8,
    0x80, 0xD0, 0x01, 0xA1, 0x03, 0x42, 0x07, 0xA1, 0x03, 0x8D, 0x9B, 0x39,
    0x82, 0x7E, 0x76, 0xFB, 0xC3, 0x9F, 0x7F, 0x76, 0xBB, 0x59, 0x3B, 0x2B,
    0x67, 0x65, 0xA2, 0x03, 0x42, 0x07, 0x84, 0x0E, 0x08, 0x1D, 0x84, 0x0E,
    0x08, 0x1D, 0x10, 0x3A, 0x20, 0x74, 0x40, 0xE8, 0x80, 0xD0, 0x01, 0xA1,
    0x03, 0x42, 0x07, 0xA1, 0x03, 0x42, 0x07, 0x84, 0x0E, 0x08, 0x1D, 0x10,
    0x3A, 0x20, 0x74, 0x40, 0xE8, 0x40, 0xDC, 0x33, 0x6E, 0x3C, 0x4A, 0xEF,
    0x8D, 0xD6, 0xE7, 0xFE, 0x6B, 0xB7, 0x78, 0x7E, 0x98, 0xE8, 0x80, 0xD0,
    0x01, 0xA1, 0x03, 0x42, 0x07, 0x84, 0x0E, 0x42, 0x07, 0x84, 0x0E, 0x08,
    0x1D, 0x10, 0x3A, 0x10, 0x9B, 0x71, 0xF1, 0x4D, 0xAC, 0x19, 0xC1, 0x86,
    0xDA, 0xBD, 0x36, 0xF2, 0x30, 0xD1, 0x01, 0xA1, 0x03, 0x42, 0x07, 0xA1,
    0x03, 0x42, 0x07, 0x84, 0x0E, 0x08, 0x1D, 0x10, 0x3A, 0x20, 0x74, 0x20,
    0x36, 0xE3, 0xD2, 0xF6, 0x3D, 0xDE, 0x5A, 0xD9, 0x50, 0x73, 0x0F, 0x3A,
    0x13, 0x1D, 0x10, 0x3A, 0x20, 0x74, 0x40, 0xE8, 0x20, 0x74, 0x40, 0xE8,
    0x80, 0xD0, 0x01, 0xA1, 0x03, 0x42, 0x07, 0x62, 0x33, 0x2E, 0x36, 0xE8,
    0x6C, 0xBC, 0x61, 0xA2, 0x03, 0x42, 0x07, 0xA1, 0x03, 0x42, 0x07, 0x84,
    0x0E, 0x08, 0x1D, 0x10, 0x3A, 0x20, 0x74, 0x40, 0xE8, 0x40, 0x6C, 0xC6,
    0x65, 0x0A, 0x1B, 0x65, 0x43, 0x6F, 0xD5, 0xD9, 0x6E, 0x33, 0xD1, 0x01,
    0xA1, 0x03, 0x42, 0x07, 0x84, 0x0E, 0x08, 0x1D, 0x10, 0x3A, 0x20, 0x74,
    0x10, 0x3A, 0x20, 0x74, 0x20, 0x36, 0xE3, 0x48, 0x4B, 0xDF, 0x88, 0x6A,
    0xD3, 0xCE, 0x44, 0x07, 0x84, 0x0E, 0x08, 0x1D, 0x10, 0x3A, 0x20, 0x74,
    0x40, 0xE8, 0x80, 0xD0, 0x41, 0xE8, 0x80, 0xD0, 0x01, 0xA1, 0x03, 0x42,
    0x07, 0x84, 0x0E, 0x08, 0x1D, 0x10, 0x3A, 0x10, 0x1F, 0x53, 0x4D, 0x63,
    0x5F, 0xD6, 0x00, 0x26, 0x3A, 0x20, 0x74, 0x10, 0x3A, 0x20, 0x74, 0x20,
    0xFE, 0x19, 0x57, 0xEA, 0x7C, 0xBA, 0x14, 0x3D, 0x6E, 0xB1, 0x9C, 0x7B,
    0x95, 0xA8, 0x5E, 0xE9, 0xFB, 0xD9, 0x44, 0x07, 0x84, 0x0E, 0x08, 0x1D,
    0x10, 0x3A, 0x08, 0x1D, 0x10, 0x3A, 0x20, 0x74, 0x40, 0xE8, 0x80, 0xD0,
    0x81, 0xF8, 0x98, 0x6A, 0xF5, 0x1B, 0x47, 0x60, 0xA2, 0x03, 0x42, 0x07,
    0x84, 0x0E, 0x08, 0x1D, 0x10, 0x3A, 0x20, 0x74, 0x10, 0x3A, 0x20, 0x74,
    0x40, 0xE8, 0x80, 0xD0, 0x01, 0xA1, 0x03, 0x42, 0x07, 0x84, 0x0E, 0x08,
    0x1D, 0x84, 0x0E, 0x08, 0x1D, 0x10, 0x3A, 0x20, 0x74, 0x40, 0xE8, 0x40,
    0x2A, 0xB8, 0x67, 0xDC, 0xE7, 0xD7, 0xB7, 0xD3, 0x02, 0x13, 0x1D, 0x10,
    0x3A, 0x20, 0x74, 0x40, 0xE8, 0x80, 0xD0, 0x01, 0xA1, 0x83, 0xD0, 0x01,
    0xA1, 0x03, 0x42, 0x07, 0xEA, 0xD7, 0x25, 0xB9, 0x0E, 0xF9, 0x0B, 0x9F,
    0x1E, 0x9F, 0x9D, 0x2A, 0xF4, 0xF4, 0xFE, 0xF1, 0x66, 0xA2, 0x03, 0x42,
    0x07, 0x84, 0x0E, 0x42, 0x07, 0x84, 0x0E, 0x08, 0x1D, 0x10, 0x3A, 0x20,
    0x74, 0x40, 0xE8, 0x40, 0x7A, 0x6C, 0xC6, 0x95, 0xBA, 0x3A, 0x2E, 0x18,
    0x67, 0xC3, 0x26, 0x3A, 0xB8, 0x74, 0x07, 0x84, 0x0E, 0x08, 0x1D, 0x10,
    0x3A, 0x20, 0x74, 0x40, 0xE8, 0x80, 0xD0, 0x01, 0xA1, 0xC3, 0xA4, 0xFC,
    0x00, 0xCE, 0xF8, 0x4C, 0xA7, 0x68, 0xFF, 0xD5, 0xFB, 0x00, 0x00, 0x00,
    0x00, 0x49, 0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82,
};
constexpr unsigned char kHeadphonesPng[] = {
    0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D,
    0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x00,
    0x08, 0x06, 0x00, 0x00, 0x00, 0x5C, 0x72, 0xA8, 0x66, 0x00, 0x00, 0x03,
    0x99, 0x49, 0x44, 0x41, 0x54, 0x78, 0xDA, 0xED, 0xDC, 0x3F, 0x4E, 0xE3,
    0x40, 0x14, 0xC0, 0xE1, 0xF1, 0x2A, 0x4D, 0x1A, 0x94, 0x82, 0x3D, 0xC1,
    0x5A, 0x6C, 0x95, 0x0B, 0x20, 0x0E, 0xE2, 0x12, 0x89, 0x53, 0x44, 0xA2,
    0x8C, 0xE4, 0x53, 0x20, 0x51, 0xFA, 0x20, 0x88, 0x0B, 0xB8, 0x8A, 0x05,
    0x27, 0x88, 0x8B, 0x88, 0x26, 0x65, 0xF6, 0x02, 0x6C, 0xC3, 0x53, 0xF4,
    0xE2, 0xF8, 0xFB, 0xFA, 0xC9, 0x1F, 0x67, 0xF8, 0xE9, 0x51, 0xCC, 0x54,
    0x25, 0xA8, 0x69, 0x9A, 0x53, 0x01, 0x52, 0x74, 0x5D, 0x57, 0x45, 0xD6,
    0xFF, 0xF2, 0x08, 0x61, 0xBE, 0x04, 0x00, 0x04, 0x00, 0x10, 0x00, 0x40,
    0x00, 0x00, 0x01, 0x00, 0x04, 0x00, 0x10, 0x00, 0x40, 0x00, 0x00, 0x01,
    0x00, 0x04, 0x00, 0x10, 0x00, 0x40, 0x00, 0x00, 0x01, 0x00, 0x04, 0x00,
    0xB8, 0x74, 0x55, 0xF6, 0x79, 0xFE, 0xBF, 0x77, 0x77, 0xB3, 0xFE, 0x01,
    0x7E, 0xDF, 0xDE, 0xA6, 0xBE, 0xFF, 0x7E, 0x1C, 0xFD, 0x15, 0x24, 0xDA,
    0x0D, 0x83, 0x09, 0x00, 0x10, 0x00, 0x40, 0x00, 0x00, 0x01, 0x00, 0x04,
    0x00, 0x10, 0x00, 0x40, 0x00, 0x00, 0x01, 0x00, 0x04, 0x00, 0x10, 0x00,
    0x40, 0x00, 0x00, 0x01, 0x00, 0x04, 0x00, 0x10, 0x00, 0x40, 0x00, 0x80,
    0xEF, 0x2C, 0xCA, 0xC4, 0xCF, 0xF3, 0x47, 0xCF, 0xD3, 0xDF, 0xAC, 0x56,
    0xB3, 0xDE, 0x00, 0x73, 0xFF, 0xFE, 0x9F, 0x1F, 0x1F, 0x65, 0xCA, 0xF7,
    0x61, 0x44, 0xEF, 0x13, 0x30, 0x01, 0x80, 0x7F, 0x01, 0x00, 0x01, 0x00,
    0x04, 0x00, 0x10, 0x00, 0x40, 0x00, 0x00, 0x01, 0x00, 0x04, 0x00, 0x10,
    0x00, 0x40, 0x00, 0x00, 0x01, 0x00, 0x04, 0x00, 0x10, 0x00, 0x40, 0x00,
    0x00, 0x01, 0x00, 0xCA, 0xD5, 0xDE, 0x07, 0x50, 0x66, 0x7E, 0x9E, 0xFF,
    0x79, 0xB3, 0xB1, 0x8B, 0x12, 0x6D, 0xDB, 0x36, 0xB4, 0xFE, 0x4F, 0x5D,
    0x87, 0xD6, 0x7F, 0x1D, 0x0E, 0xA1, 0xF5, 0xFB, 0x71, 0x34, 0x01, 0x00,
    0x02, 0x00, 0x08, 0x00, 0x20, 0x00, 0x80, 0x00, 0x00, 0x02, 0x00, 0x08,
    0x00, 0x20, 0x00, 0x80, 0x00, 0x00, 0x02, 0x00, 0x08, 0x00, 0x20, 0x00,
    0x80, 0x00, 0x00, 0x02, 0x00, 0x08, 0x00, 0x50, 0xCE, 0x71, 0x1F, 0x40,
    0xF4, 0x3C, 0x7F, 0xB6, 0xEC, 0xF3, 0xFC, 0xD1, 0xF3, 0xEC, 0x53, 0x17,
    0x7D, 0xFE, 0xD1, 0xF5, 0xD1, 0xE7, 0x9F, 0x7D, 0x1F, 0xC5, 0x6E, 0x18,
    0x4C, 0x00, 0x80, 0x00, 0x00, 0x02, 0x00, 0x08, 0x00, 0x20, 0x00, 0x80,
    0x00, 0x00, 0x02, 0x00, 0x08, 0x00, 0x20, 0x00, 0x20, 0x00, 0x80, 0x00,
    0x00, 0x02, 0x00, 0x08, 0x00, 0x20, 0x00, 0x80, 0x00, 0x00, 0xC5, 0x7D,
    0x00, 0xE7, 0x90, 0x7D, 0x9E, 0xBA, 0x38, 0xCF, 0x3F, 0xE9, 0xE7, 0x97,
    0x7D, 0x9F, 0x83, 0x09, 0x00, 0x10, 0x00, 0x40, 0x00, 0x00, 0x01, 0x00,
    0x04, 0x00, 0x10, 0x00, 0x40, 0x00, 0x00, 0x01, 0x00, 0x04, 0x00, 0x10,
    0x00, 0x40, 0x00, 0x00, 0x01, 0x00, 0x04, 0x00, 0x10, 0x00, 0x40, 0x00,
    0x80, 0x72, 0xA1, 0xF7, 0x01, 0x64, 0x9F, 0xE7, 0x77, 0x1E, 0x9C, 0xCC,
    0xFD, 0xF3, 0xF8, 0xF4, 0x14, 0x5A, 0x5F, 0xD7, 0xB5, 0x09, 0x00, 0x10,
    0x00, 0x40, 0x00, 0x00, 0x01, 0x00, 0x04, 0x00, 0x10, 0x00, 0x40, 0x00,
    0x00, 0x01, 0x00, 0x04, 0x00, 0x10, 0x00, 0x40, 0x00, 0x00, 0x01, 0x00,
    0x04, 0x00, 0x10, 0x00, 0x40, 0x00, 0x80, 0x72, 0x8E, 0xFB, 0x00, 0x4A,
    0xF2, 0x79, 0xEC, 0xF5, 0x7A, 0x1D, 0x5A, 0xDF, 0xF7, 0xBD, 0x5D, 0x30,
    0x63, 0xD1, 0xFD, 0xF3, 0xFA, 0xF2, 0x12, 0x5A, 0xBF, 0x6D, 0x5B, 0x13,
    0x00, 0x20, 0x00, 0x80, 0x00, 0x00, 0x02, 0x00, 0x08, 0x00, 0x20, 0x00,
    0x80, 0x00, 0x00, 0x02, 0x00, 0x08, 0x00, 0x20, 0x00, 0x80, 0x00, 0x00,
    0x02, 0x00, 0x08, 0x00, 0x20, 0x00, 0x80, 0x00, 0x00, 0x02, 0x00, 0x08,
    0x00, 0x20, 0x00, 0x20, 0x00, 0x1E, 0x01, 0x08, 0x00, 0x20, 0x00, 0x80,
    0x00, 0x00, 0x02, 0x00, 0x08, 0x00, 0x20, 0x00, 0x80, 0x00, 0x00, 0x02,
    0x00, 0x08, 0x00, 0x20, 0x00, 0x80, 0x00, 0x00, 0x02, 0x00, 0x08, 0x00,
    0x20, 0x00, 0x80, 0x00, 0x00, 0x02, 0x00, 0x08, 0x00, 0x20, 0x00, 0x80,
    0x00, 0x00, 0x02, 0x00, 0x08, 0x00, 0x20, 0x00, 0x80, 0x00, 0x00, 0x02,
    0x00, 0x08, 0x00, 0x20, 0x00, 0x80, 0x00, 0x00, 0x02, 0x00, 0xFC, 0xCC,
    0x22, 0xFB, 0x03, 0x6C, 0xDB, 0x36, 0xB4, 0xFE, 0x79, 0xB3, 0xF1, 0x2B,
    0xF2, 0x63, 0x7D, 0xDF, 0xA7, 0xEE, 0x5F, 0x13, 0x00, 0x20, 0x00, 0x80,
    0x00, 0x00, 0x02, 0x00, 0x08, 0x00, 0x20, 0x00, 0x80, 0x00, 0x00, 0x02,
    0x00, 0x08, 0x00, 0x20, 0x00, 0x80, 0x00, 0x00, 0x02, 0x00, 0x08, 0x00,
    0x20, 0x00, 0x80, 0x00, 0x00, 0xFF, 0x51, 0x35, 0x4D, 0x73, 0x8A, 0xBC,
    0xC0, 0xC3, 0xFD, 0x7D, 0xE8, 0x03, 0xDC, 0xAC, 0x56, 0x7E, 0x05, 0x66,
    0xEB, 0xEB, 0x70, 0x08, 0xAD, 0x7F, 0x7B, 0x7F, 0x37, 0x01, 0x00, 0x02,
    0x00, 0x08, 0x00, 0x20, 0x00, 0x80, 0x00, 0x00, 0x02, 0x00, 0x08, 0x00,
    0x20, 0x00, 0x80, 0x00, 0x80, 0x00, 0x00, 0x02, 0x00, 0x08, 0x00, 0x20,
    0x00, 0x80, 0x00, 0x00, 0x02, 0x00, 0x5C, 0xA7, 0x45, 0x99, 0xF8, 0x79,
    0x68, 0xF7, 0x09, 0x30, 0xE5, 0xFD, 0x6B, 0x02, 0x00, 0x04, 0x00, 0x10,
    0x00, 0x40, 0x00, 0x00, 0x01, 0x00, 0x04, 0x00, 0x10, 0x00, 0x40, 0x00,
    0x00, 0x01, 0x00, 0x04, 0x00, 0x10, 0x00, 0x40, 0x00, 0x00, 0x01, 0x00,
    0x04, 0x00, 0x10, 0x00, 0xA0, 0x9C, 0xE9, 0x3E, 0x80, 0xFD, 0x38, 0xA6,
    0x7E, 0x81, 0xEC, 0xF7, 0x07, 0x13, 0x00, 0x20, 0x00, 0x80, 0x00, 0x00,
    0x02, 0x00, 0x08, 0x00, 0x20, 0x00, 0x80, 0x00, 0x00, 0x02, 0x00, 0x08,
    0x00, 0x20, 0x00, 0x80, 0x00, 0x00, 0x02, 0x00, 0x08, 0x00, 0x20, 0x00,
    0x80, 0x00, 0x00, 0xE5, 0x02, 0xEF, 0x03, 0xD8, 0x0D, 0x43, 0x68, 0xFD,
    0x72, 0xB9, 0xF4, 0x2B, 0x30, 0x5B, 0xC7, 0xE3, 0xD1, 0x04, 0x00, 0x08,
    0x00, 0x20, 0x00, 0x80, 0x00, 0x00, 0x02, 0x00, 0x08, 0x00, 0x20, 0x00,
    0x80, 0x00, 0x00, 0x02, 0x00, 0x08, 0x00, 0x20, 0x00, 0x80, 0x00, 0x00,
    0x02, 0x00, 0x08, 0x00, 0x20, 0x00, 0xC0, 0x77, 0xAA, 0xE8, 0x0B, 0x34,
    0x4D, 0x73, 0xF2, 0x18, 0x21, 0x47, 0xD7, 0x75, 0x95, 0x09, 0x00, 0x10,
    0x00, 0x40, 0x00, 0x00, 0x01, 0x00, 0x04, 0x00, 0x10, 0x00, 0x40, 0x00,
    0x00, 0x01, 0x00, 0x04, 0x00, 0x04, 0x00, 0x10, 0x00, 0x40, 0x00, 0x00,
    0x01, 0x00, 0x04, 0x00, 0x10, 0x00, 0xE0, 0x2A, 0xFD, 0x03, 0xD1, 0x5F,
    0x5E, 0x3E, 0xC1, 0xE8, 0x3E, 0x15, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45,
    0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82,
};

constexpr int kSampleRate = 48000;
constexpr int kFrame = 960; // 20 ms @ 48 kHz, mono
constexpr int kMaxQueuedFrames = 10;
constexpr int kVoiceGatePeak = 400; // simple noise gate (0..32767)
constexpr int kVoiceHangFrames = 15;
constexpr size_t kMaxKeyBytes = 48;
constexpr const char *kLobby = "lobby";

// Packets: client -> server: [0][room key] hello, [1][opus] voice, [2][text] log, [3][pos] position
//          server -> client: [1][sender id:2][volume:1][opus], [4][player id:2][members:1] reply to hello
enum : uint8_t { kPktHello = 0, kPktVoice = 1, kPktDiag = 2, kPktPos = 3, kPktAck = 4 };

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, kTag, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, kTag, __VA_ARGS__)

// Keep only letters, digits and "_" (max 16), lower case, so "K7m2" and "k7m2" are the same PIN.
std::string sanitizePin(std::string_view value) {
  std::string out;
  for (const char c : value) {
    if (std::isalnum(static_cast<unsigned char>(c)) || c == '_') {
      out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    if (out.size() >= 16) break;
  }
  return out;
}

std::string hashHex(const std::string &text) { // FNV-1a 64 bit
  uint64_t h = 1469598103934665603ULL;
  for (const unsigned char c : text) {
    h ^= c;
    h *= 1099511628211ULL;
  }
  char buf[17];
  std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
  return buf;
}

int64_t nowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

struct Peer {
  OpusDecoder *dec = nullptr;
  std::deque<std::vector<int16_t>> queue;
  bool primed = false;
  float target = 1.0f; // volume the server asked for (0..1, from distance)
  float current = 1.0f; // smoothed, avoids clicks when the distance changes
};

class VoiceEngine {
public:
  VoiceEngine() {
    for (auto &v : mPeerVol) v = 1.0f;
  }

  void start() {
    if (mRunning.exchange(true)) {
      return;
    }
    int err = 0;
    mEncoder = opus_encoder_create(kSampleRate, 1, OPUS_APPLICATION_VOIP, &err);
    if (!mEncoder || err != OPUS_OK) {
      LOGE("opus_encoder_create failed: %d", err);
      mRunning = false;
      return;
    }
    opus_encoder_ctl(mEncoder, OPUS_SET_BITRATE(24000));
    opus_encoder_ctl(mEncoder, OPUS_SET_COMPLEXITY(5));
    opus_encoder_ctl(mEncoder, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));

    mIn = openStream(AAUDIO_DIRECTION_INPUT);
    mOut = openStream(AAUDIO_DIRECTION_OUTPUT);
    if (!mIn) {
      LOGE("Mic stream failed. Is the microphone permission granted to the launcher?");
    }
    if (!mOut) {
      LOGE("Speaker stream failed.");
    }

    mNetThread = std::thread([this] { netLoop(); });
    if (mIn) {
      mCaptureThread = std::thread([this] { captureLoop(); });
    }
    if (mOut) {
      mPlayThread = std::thread([this] { playLoop(); });
    }
    LOGI("Started, server %s:%d", VC_SERVER_HOST, VC_SERVER_PORT);
  }

  void stop() {
    if (!mRunning.exchange(false)) {
      return;
    }
    if (mCaptureThread.joinable()) mCaptureThread.join();
    if (mPlayThread.joinable()) mPlayThread.join();
    if (mNetThread.joinable()) mNetThread.join();

    closeStream(mIn);
    closeStream(mOut);
    if (mSock >= 0) {
      close(mSock);
      mSock = -1;
    }
    if (mEncoder) {
      opus_encoder_destroy(mEncoder);
      mEncoder = nullptr;
    }
    clearPeers();
    mReady = false;
    LOGI("Stopped");
  }

  // Room 0 = off (silent), unless the game bridge provides a world key (not available yet).
  // Room 1..99 + PIN = a private group. Inside the group the server fades the voice with distance.
  void setRoom(int room) { mRoomNumber = room; }
  void setPin(const std::string &pin) {
    std::lock_guard lock(mRoomMutex);
    mRoomPin = pin;
  }

  // Short status text; the net thread sends it to the server, which prints it in Termux.
  void note(const std::string &text) {
    LOGI("%s", text.c_str());
    std::lock_guard lock(mDiagMutex);
    if (mDiag.size() < 30) mDiag.push_back(text);
  }

  void setMuted(bool muted) { mMuted = muted; }
  void setDeafened(bool deafened) { mDeafened = deafened; }
  // Player ids are assigned by the server in join order (1, 2, 3...). 0.0 = muted.
  void setPeerVolume(int id, float volume) {
    if (id >= 1 && id <= kMaxTrackedPeers) mPeerVol[id - 1] = volume;
  }
  void setVolume(float volume) { mVolume = volume; }

private:
  std::atomic_bool mRunning{false};
  std::atomic_bool mMuted{false};
  std::atomic_bool mDeafened{false};
  std::atomic<float> mPeerVol[kMaxTrackedPeers];
  std::atomic<float> mVolume{1.0f};
  std::atomic_int mSock{-1};
  sockaddr_storage mServer{}; // where the relay server is
  socklen_t mServerLen = 0;

  std::atomic_bool mSendErrNoted{false};
  void sendPacket(const void *data, size_t len) {
    const ssize_t r =
        sendto(mSock, data, len, 0, reinterpret_cast<const sockaddr *>(&mServer), mServerLen);
    if (r < 0 && !mSendErrNoted.exchange(true)) {
      note(std::string("send error: ") + std::strerror(errno));
    }
  }
  std::atomic_int mRoomNumber{0};
  std::atomic_bool mReady{false}; // true when we are in a real room and the server knows it
  std::atomic<int64_t> mLastAckMs{0}; // last time the server answered our hello
  std::atomic_bool mPingRequest{false}; // set by the net thread, played by the play thread

  std::mutex mRoomMutex;
  std::string mRoomPin;
  std::mutex mDiagMutex;
  std::vector<std::string> mDiag;

  OpusEncoder *mEncoder = nullptr;
  AAudioStream *mIn = nullptr;
  AAudioStream *mOut = nullptr;
  std::thread mCaptureThread, mPlayThread, mNetThread;

  std::mutex mPeersMutex;
  std::unordered_map<uint16_t, Peer> mPeers;

  void clearPeers() {
    std::lock_guard lock(mPeersMutex);
    for (auto &[id, peer] : mPeers) {
      if (peer.dec) opus_decoder_destroy(peer.dec);
    }
    mPeers.clear();
  }

  // The room we WANT to be in right now.
  std::string desiredKey() {
    std::string pin;
    {
      std::lock_guard lock(mRoomMutex);
      pin = mRoomPin;
    }
    const int room = mRoomNumber;
    if (room > 0) return "r" + std::to_string(room) + "-" + pin;
    const std::string world = gamebridge::getWorldKey();
    if (!world.empty()) return "w" + hashHex(world) + "-" + pin;
    return kLobby;
  }

  static AAudioStream *openStream(aaudio_direction_t dir) {
    AAudioStreamBuilder *b = nullptr;
    if (AAudio_createStreamBuilder(&b) != AAUDIO_OK) return nullptr;
    AAudioStreamBuilder_setDirection(b, dir);
    AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
    AAudioStreamBuilder_setChannelCount(b, 1);
    AAudioStreamBuilder_setSampleRate(b, kSampleRate);
    AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    if (dir == AAUDIO_DIRECTION_INPUT) {
      AAudioStreamBuilder_setInputPreset(b, AAUDIO_INPUT_PRESET_VOICE_COMMUNICATION);
    } else {
      AAudioStreamBuilder_setUsage(b, AAUDIO_USAGE_GAME);
    }
    AAudioStream *s = nullptr;
    aaudio_result_t r = AAudioStreamBuilder_openStream(b, &s);
    AAudioStreamBuilder_delete(b);
    if (r != AAUDIO_OK) {
      LOGE("openStream(%d) failed: %s", dir, AAudio_convertResultToText(r));
      return nullptr;
    }
    if (AAudioStream_requestStart(s) != AAUDIO_OK) {
      AAudioStream_close(s);
      return nullptr;
    }
    return s;
  }

  static void closeStream(AAudioStream *&s) {
    if (s) {
      AAudioStream_requestStop(s);
      AAudioStream_close(s);
      s = nullptr;
    }
  }

  bool openSocket() {
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo *res = nullptr;
    const std::string port = std::to_string(VC_SERVER_PORT);
    if (getaddrinfo(VC_SERVER_HOST, port.c_str(), &hints, &res) != 0 || !res) {
      LOGE("Cannot resolve %s", VC_SERVER_HOST);
      return false;
    }
    // Not connect()ed on purpose: a connected UDP socket silently drops replies that come from a
    // different IP than the one we sent to, which is what tunnels (playit, ngrok...) often do.
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0 || res->ai_addrlen > sizeof(mServer)) {
      LOGE("Socket create failed");
      if (fd >= 0) close(fd);
      freeaddrinfo(res);
      return false;
    }
    std::memcpy(&mServer, res->ai_addr, res->ai_addrlen);
    mServerLen = res->ai_addrlen;
    freeaddrinfo(res);
    timeval tv{0, 50 * 1000};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    const int old = mSock.exchange(fd);
    if (old >= 0) { // give other threads a moment to leave send() before the old fd is closed
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      close(old);
    }
    return true;
  }

  void sendHello(const std::string &key) {
    unsigned char hello[1 + kMaxKeyBytes];
    hello[0] = kPktHello;
    const size_t len = std::min<size_t>(key.size(), kMaxKeyBytes);
    std::memcpy(hello + 1, key.data(), len);
    sendPacket(hello, 1 + len);
  }

  void sendPosition(const gamebridge::PlayerState &p) {
    unsigned char msg[1 + 3 * 4 + 1];
    msg[0] = kPktPos;
    std::memcpy(msg + 1, &p.x, 4); // little endian on Android (arm64)
    std::memcpy(msg + 5, &p.y, 4);
    std::memcpy(msg + 9, &p.z, 4);
    msg[13] = p.dimension;
    sendPacket(msg, sizeof(msg));
  }

  // Networking: room handling, position updates, receiving voice.
  void netLoop() {
    while (mRunning && !openSocket()) {
      std::this_thread::sleep_for(std::chrono::seconds(3));
    }
    note(std::string("mod started: mic=") + (mIn ? "ok" : "FAILED") +
         " speaker=" + (mOut ? "ok" : "FAILED"));
    note(std::string("build: ping-v4, server ") + VC_SERVER_HOST + ":" +
         std::to_string(VC_SERVER_PORT));

    std::string pending, announced;
    int unanswered = 0;
    bool connectedNoted = false;
    bool rxNoted = false, rxErrNoted = false; // diagnostics: first packet / receive error
    int lastMembers = -1; // players in the room at the last ack (-1 = unknown)
    auto pendingSince = std::chrono::steady_clock::now();
    auto lastHello = std::chrono::steady_clock::time_point{};
    auto lastPos = std::chrono::steady_clock::time_point{};
    unsigned char buf[1500];

    while (mRunning) {
      const auto now = std::chrono::steady_clock::now();

      // 1) Which room do we want? Wait 600 ms after the last change (PIN typing).
      const std::string desired = desiredKey();
      if (desired != pending) {
        pending = desired;
        pendingSince = now;
      }
      bool announceNow = false;
      if (pending != announced && now - pendingSince >= std::chrono::milliseconds(600)) {
        announced = pending;
        announceNow = true;
        unanswered = 0;
        connectedNoted = false;
        rxNoted = false;
        lastMembers = -1;
        clearPeers(); // forget everyone from the old room
        note("room: " + announced);
      }
      mReady = (pending == announced) && !announced.empty() && announced != kLobby;

      // 2) Hello (keeps us registered in the room on the server).
      // Hello every 0.5 s until the server answers, then every 2 s. If the server stays silent
      // (lost packets, network change, stale tunnel) open a fresh socket and try again.
      const bool acked = mLastAckMs != 0 && nowMs() - mLastAckMs < 6000;
      if (acked) unanswered = 0;
      const auto helloEvery = acked ? std::chrono::milliseconds(2000) : std::chrono::milliseconds(500);
      if (!announced.empty() && (announceNow || now - lastHello >= helloEvery)) {
        sendHello(announced);
        lastHello = now;
        if (!acked) ++unanswered;
      }
      if (unanswered >= 10) {
        note("no reply from server, reconnecting");
        unanswered = 0;
        connectedNoted = false;
        mLastAckMs = 0;
        lastMembers = -1;
        while (mRunning && !openSocket()) std::this_thread::sleep_for(std::chrono::seconds(2));
        lastHello = std::chrono::steady_clock::time_point{};
        continue;
      }

      // 3) Our position, 10 times per second (only if the game bridge has one).
      if (mReady && now - lastPos >= std::chrono::milliseconds(100)) {
        gamebridge::PlayerState p;
        if (gamebridge::getLocalPlayer(p)) sendPosition(p);
        lastPos = now;
      }

      // 4) Status messages for the server log.
      std::vector<std::string> pendingNotes;
      {
        std::lock_guard lock(mDiagMutex);
        pendingNotes.swap(mDiag);
      }
      for (const auto &text : pendingNotes) {
        unsigned char msg[1 + 120];
        msg[0] = kPktDiag;
        const size_t len = std::min<size_t>(text.size(), 120);
        std::memcpy(msg + 1, text.data(), len);
        sendPacket(msg, 1 + len);
      }

      // 5) Incoming voice: [1][id:2][volume:1][opus].
      const ssize_t n = recvfrom(mSock, buf, sizeof(buf), 0, nullptr, nullptr);
      if (n > 0 && !rxNoted) {
        rxNoted = true;
        note("rx first packet: type " + std::to_string(buf[0]) + ", " + std::to_string(n) + " bytes");
      }
      if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR && !rxErrNoted) {
        rxErrNoted = true;
        note(std::string("rx error: ") + std::strerror(errno));
      }
      if (n >= 4 && buf[0] == kPktAck) {
        mLastAckMs = nowMs();
        // Ping only when another player is involved: someone joins or leaves the room, or we join a
        // room that already has someone in it. Joining an empty room is silent.
        const int members = buf[3];
        const bool firstAck = lastMembers < 0;
        if ((firstAck && members > 1) || (!firstAck && members != lastMembers)) {
          mPingRequest = true;
          note("ping: " + std::to_string(members) + " in room");
        }
        lastMembers = members;
        if (!connectedNoted) {
          connectedNoted = true;
          note("connected: player " + std::to_string((buf[1] << 8) | buf[2]) + ", " +
               std::to_string(buf[3]) + " in room");
        }
        continue;
      }
      if (n < 5 || buf[0] != kPktVoice || !mReady) continue;

      const uint16_t id = static_cast<uint16_t>((buf[1] << 8) | buf[2]);
      const float volume = static_cast<float>(buf[3]) / 255.0f;
      int16_t pcm[kFrame];
      std::lock_guard lock(mPeersMutex);
      Peer &peer = mPeers[id];
      if (!peer.dec) {
        int err = 0;
        peer.dec = opus_decoder_create(kSampleRate, 1, &err);
        if (!peer.dec || err != OPUS_OK) {
          peer.dec = nullptr;
          mPeers.erase(id);
          continue;
        }
        peer.current = volume; // start at the right loudness
      }
      peer.target = volume;
      const int got = opus_decode(peer.dec, buf + 4, static_cast<opus_int32>(n - 4),
                                  pcm, kFrame, 0);
      if (got <= 0) continue;
      std::vector<int16_t> frame(kFrame, 0);
      std::copy(pcm, pcm + std::min(got, kFrame), frame.begin());
      peer.queue.push_back(std::move(frame));
      while (peer.queue.size() > kMaxQueuedFrames) peer.queue.pop_front();
    }
  }

  // Reads the mic, encodes 20 ms frames and sends them.
  void captureLoop() {
    int16_t pcm[kFrame];
    unsigned char out[1 + 400];
    int hang = 0;

    while (mRunning) {
      int got = 0;
      while (got < kFrame && mRunning) {
        const int32_t r = AAudioStream_read(mIn, pcm + got, kFrame - got, 100 * 1000000LL);
        if (r < 0) {
          std::this_thread::sleep_for(std::chrono::milliseconds(20));
          break;
        }
        got += r;
      }
      if (got < kFrame || mMuted || mDeafened || !mReady || mSock < 0) continue;

      int peak = 0;
      for (int i = 0; i < kFrame; ++i) peak = std::max(peak, std::abs(static_cast<int>(pcm[i])));
      if (peak > kVoiceGatePeak) {
        hang = kVoiceHangFrames;
      } else if (hang > 0) {
        --hang;
      }
      if (hang == 0) continue; // silence: don't waste bandwidth

      const opus_int32 bytes = opus_encode(mEncoder, pcm, kFrame, out + 1, sizeof(out) - 1);
      if (bytes > 0) {
        out[0] = kPktVoice;
        sendPacket(out, static_cast<size_t>(bytes) + 1);
      }
    }
  }

  // Mixes every speaker's queued frame (scaled by distance) and writes it to the speaker.
  void playLoop() {
    int16_t mix[kFrame];
    int32_t acc[kFrame];
    size_t pingPos = kPingLen; // kPingLen = not playing

    while (mRunning) {
      std::memset(acc, 0, sizeof(acc));
      {
        std::lock_guard lock(mPeersMutex);
        for (auto &[id, peer] : mPeers) {
          if (!peer.primed) {
            if (peer.queue.size() < 2) continue; // small jitter buffer
            peer.primed = true;
          }
          if (peer.queue.empty()) {
            peer.primed = false;
            continue;
          }
          const auto &frame = peer.queue.front();
          peer.current += (peer.target - peer.current) * 0.25f;
          const float personal =
              (id >= 1 && id <= kMaxTrackedPeers) ? mPeerVol[id - 1].load() : 1.0f;
          const float gain = personal * peer.current;
          if (!mDeafened && gain > 0.001f) {
            for (int i = 0; i < kFrame; ++i) acc[i] += static_cast<int32_t>(frame[i] * gain);
          }
          peer.queue.pop_front();
        }
      }
      // Join / leave ping (mixed in like a voice, silent while deafened).
      if (mPingRequest.exchange(false) && !mDeafened) pingPos = 0;
      if (pingPos < kPingLen) {
        for (int i = 0; i < kFrame && pingPos < kPingLen; ++i, ++pingPos) acc[i] += kPingPcm[pingPos];
      }
      const float master = mVolume;
      for (int i = 0; i < kFrame; ++i) {
        const int32_t v = static_cast<int32_t>(acc[i] * master);
        mix[i] = static_cast<int16_t>(std::clamp(v, -32768, 32767));
      }
      const int32_t r = AAudioStream_write(mOut, mix, kFrame, 100 * 1000000LL);
      if (r < 0) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
  }
};

class VoiceChatMod {
public:
  static VoiceChatMod &instance() {
    static VoiceChatMod mod;
    return mod;
  }

  VoiceChatMod() : mSelf(*ll::mod::NativeMod::current()) {}

  bool load() {
    mSelf.getLogger().info("Voice chat loaded");
    return true;
  }

  bool enable() {
    gamebridge::setLogCallback(&VoiceChatMod::onBridgeLog);
    gamebridge::init();

    const bool moduleOk =
        pl::modmenu::ModuleBuilder(kModuleId, "Voice Chat")
            .modId(mSelf.getId())
            .description("Proximity voice chat over a UDP relay server.")
            .defaultEnabled(true)
            .onToggle(onModuleToggle)
            .config(kVolumeKey, "Volume", pl::modmenu::ConfigType::SliderInt, "100", "0", "200")
            .config(kRoomKey, "Room (0 = off, 1-99 = your group)",
                    pl::modmenu::ConfigType::SliderInt, "0", "0", "99")
            // Type 6 = text box in the launcher's Mod Menu (opens the keyboard).
            .config(kPinKey, "Room PIN (type with keyboard)",
                    static_cast<pl::modmenu::ConfigType>(6), "", "", "")
            .config("vol_1", "Player 1 volume (0 = mute)", pl::modmenu::ConfigType::SliderInt, "100", "0", "200")
            .config("vol_2", "Player 2 volume (0 = mute)", pl::modmenu::ConfigType::SliderInt, "100", "0", "200")
            .config("vol_3", "Player 3 volume (0 = mute)", pl::modmenu::ConfigType::SliderInt, "100", "0", "200")
            .config("vol_4", "Player 4 volume (0 = mute)", pl::modmenu::ConfigType::SliderInt, "100", "0", "200")
            .config("vol_5", "Player 5 volume (0 = mute)", pl::modmenu::ConfigType::SliderInt, "100", "0", "200")
            .config("vol_6", "Player 6 volume (0 = mute)", pl::modmenu::ConfigType::SliderInt, "100", "0", "200")
            .config(kTestModeKey, "TEST: fake position (0 = off, 1 = on)",
                    pl::modmenu::ConfigType::SliderInt, "0", "0", "1")
            .config(kTestXKey, "TEST: my X position", pl::modmenu::ConfigType::SliderInt, "0", "-500", "500")
            .config(kTestZKey, "TEST: my Z position", pl::modmenu::ConfigType::SliderInt, "0", "-500", "500")
            .onConfigChanged(onConfigChanged)
            .registerModule();

    const bool micOk =
        moduleOk &&
        pl::modmenu::ButtonBuilder(kMicButtonId, "Voice Chat Mic Mute")
            .moduleId(kModuleId)
            .label("Mic")
            .behavior(pl::modmenu::ButtonBehavior::Toggle)
            .stylePreset(pl::modmenu::ButtonStylePreset::Accent)
            .styleColors(0x01000000U, 0xFFE04A4AU, 0x01000000U) // red when muted
            .textColor(0xFFFFFFFFU)
            .activeTextColor(0xFFFFFFFFU)
            .pngIcon(kMicPng)
            .onEvent(onButtonEvent)
            .registerButton();

    const bool deafenOk =
        moduleOk &&
        pl::modmenu::ButtonBuilder(kDeafenButtonId, "Voice Chat Deafen")
            .moduleId(kModuleId)
            .label("Deaf")
            .behavior(pl::modmenu::ButtonBehavior::Toggle)
            .stylePreset(pl::modmenu::ButtonStylePreset::Accent)
            .styleColors(0x01000000U, 0xFFE04A4AU, 0x01000000U) // red when deafened
            .textColor(0xFFFFFFFFU)
            .activeTextColor(0xFFFFFFFFU)
            .pngIcon(kHeadphonesPng)
            .onEvent(onButtonEvent)
            .registerButton();
    const bool buttonOk = micOk && deafenOk;

    if (!moduleOk || !buttonOk) {
      mSelf.getLogger().error("Mod Menu registration failed (module={} button={})",
                              moduleOk, buttonOk);
    }
    mEngine.start();
    return true;
  }

  bool disable() {
    mEngine.stop();
    unregisterMenu();
    gamebridge::shutdown();
    return true;
  }

  bool unload() {
    mEngine.stop();
    unregisterMenu();
    gamebridge::shutdown();
    return true;
  }

private:
  ll::mod::NativeMod &mSelf;
  VoiceEngine mEngine;

  void unregisterMenu() {
    pl::modmenu::unregisterButton(kMicButtonId);
    pl::modmenu::unregisterButton(kDeafenButtonId);
    pl::modmenu::unregisterModule(kModuleId);
  }

  static void onBridgeLog(const std::string &text) { instance().mEngine.note(text); }

  static void onModuleToggle(std::string_view moduleId, bool enabled) {
    if (moduleId != kModuleId) return;
    instance().mEngine.note(std::string("module toggle: ") + (enabled ? "ON" : "OFF"));
    if (enabled) {
      instance().mEngine.start();
    } else {
      instance().mEngine.stop();
    }
  }

  static void onConfigChanged(std::string_view moduleId, std::string_view key,
                              std::string_view value) {
    if (moduleId != kModuleId) return;
    VoiceEngine &engine = instance().mEngine;
    engine.note("config " + std::string(key) + "=" + std::string(value));

    if (key == kPinKey) {
      engine.setPin(sanitizePin(value));
      return;
    }
    const int v = std::atoi(std::string(value).c_str());
    if (key == kRoomKey) {
      engine.setRoom(std::clamp(v, 0, 99));
    } else if (key == kVolumeKey) {
      engine.setVolume(std::clamp(v, 0, 200) / 100.0f);
    } else if (key == kTestModeKey) {
      gamebridge::setTestMode(v != 0);
    } else if (key == kTestXKey) {
      gamebridge::setTestX(static_cast<float>(v));
    } else if (key == kTestZKey) {
      gamebridge::setTestZ(static_cast<float>(v));
    } else if (key.size() > 4 && key.substr(0, 4) == "vol_") {
      const int id = std::atoi(std::string(key.substr(4)).c_str());
      engine.setPeerVolume(id, std::clamp(v, 0, 200) / 100.0f);
    }
  }

  static void onButtonEvent(std::string_view buttonId, pl::modmenu::ButtonEvent event,
                            float value) {
    if (event != pl::modmenu::ButtonEvent::StateChanged) return;
    if (buttonId == kMicButtonId) {
      instance().mEngine.setMuted(value > 0.5f);
    } else if (buttonId == kDeafenButtonId) {
      instance().mEngine.setDeafened(value > 0.5f);
    }
  }
};

} // namespace

PL_REGISTER_MOD(VoiceChatMod, VoiceChatMod::instance())
