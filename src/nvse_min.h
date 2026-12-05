// Minimal declarations of the xNVSE plugin ABI (layouts as in xNVSE's nvse/PluginAPI.h).
// Only the fields this plugin uses are declared; the structs are only ever used through pointers
// handed to us by xNVSE, so declaring a prefix of each is safe.
#pragma once
#include <cstdint>

typedef std::uint32_t UInt32;
typedef UInt32 PluginHandle;

constexpr UInt32 kPluginHandle_Invalid = 0xFFFFFFFF;
constexpr UInt32 kInterface_Messaging = 2;

// MAKE_NEW_VEGAS_VERSION(4, 0, 525): the Steam/GOG 1.4.0.525 runtime that xNVSE supports.
constexpr UInt32 RUNTIME_VERSION_1_4_0_525 = (4u << 24) | (0u << 16) | (525u << 4);

struct NVSEInterface {
    UInt32 nvseVersion;
    UInt32 runtimeVersion;
    UInt32 editorVersion;
    UInt32 isEditor;
    void* RegisterCommand;
    void* SetOpcodeBase;
    void* (*QueryInterface)(UInt32 id);
    PluginHandle (*GetPluginHandle)(void);
};

struct NVSEMessagingInterface {
    struct Message {
        const char* sender;
        UInt32 type;
        UInt32 dataLen;
        void* data;
    };
    typedef void (*EventCallback)(Message* msg);

    enum {
        kMessage_PostLoad = 0,
        kMessage_DeferredInit = 18,
        kMessage_MainGameLoop = 20,  // sent once per frame from the game's main loop
    };

    UInt32 version;
    bool (*RegisterListener)(PluginHandle listener, const char* sender, EventCallback handler);
    bool (*Dispatch)(PluginHandle sender, UInt32 messageType, void* data, UInt32 dataLen, const char* receiver);
};

struct PluginInfo {
    enum { kInfoVersion = 1 };
    UInt32 infoVersion;
    const char* name;
    UInt32 version;
};
