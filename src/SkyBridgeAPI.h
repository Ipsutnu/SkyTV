#pragma once
#include <cstdint>
#include <Windows.h>

namespace SkyBridge
{
    inline constexpr std::uint32_t AbiVersion = 1;
    inline constexpr std::uint32_t TVChannel = 12, BilliardsChannel = 13;
    inline constexpr std::uint32_t FirstPrivateChannel = 10, LastPrivateChannel = 25;
    inline constexpr std::uint32_t FirstPublicChannel = 26, LastPublicChannel = 255;
    inline constexpr std::uint32_t MaxKind = 15, MaxSession = 65535;
    inline constexpr std::uint64_t PayloadMask = (std::uint64_t{1} << 35) - 1;
    inline constexpr std::uint32_t SendCapacity = 4, ReceiveCapacity = 64;
    using ChannelHandle = std::uint32_t;

    enum class Priority : std::uint32_t { Discovery, Normal, Critical };
    enum class Status : std::uint32_t { NoGame, Disabled, PlayerHubUnavailable, Active };
    enum class SendResult : std::uint32_t { Queued, InvalidChannel, InvalidPacket, Inactive, QueueFull };

    struct Message
    {
        std::uint32_t kind{}, session{};
        std::uint64_t data{};
    };

    struct SendOptions
    {
        Priority priority{Priority::Normal};
        std::uint32_t distanceActor{}; // Local reference to the remote session owner, not a recipient.
    };

    struct ReceivedPacket
    {
        std::uint32_t kind{}, session{}, serial{}, actor{};
        std::uint64_t data{};
    };

    struct ReceiveRule
    {
        std::uint32_t kind{};
        Priority priority{Priority::Normal};
        std::uint64_t mask{}, value{};
        std::uint32_t wake{}; // 1 allows passive wake for a fresh matching announcement.
    };

    // Use on Skyrim's game thread. Handles and receive rules last until the process exits.
    struct API
    {
        std::uint32_t abiVersion, structSize;
        ChannelHandle (*registerChannel)(std::uint32_t number, const char* modId);
        bool (*addReceiveRule)(ChannelHandle, const ReceiveRule*);
        Status (*status)();
        bool (*requestEnableForSend)();
        void (*markActivity)(ChannelHandle);
        bool (*ready)(ChannelHandle);
        SendResult (*send)(ChannelHandle, const Message*, const SendOptions*);
        bool (*receive)(ChannelHandle, ReceivedPacket*);
        void (*clear)(ChannelHandle, std::uint32_t session); // 0 clears all queued sessions on this channel.
        bool (*setSessionPosition)(ChannelHandle, std::uint32_t session, std::uint32_t actor, float x, float y, float z);
    };

    inline const API* Get()
    {
        const auto module = GetModuleHandleW(L"SkyBridge.dll");
        if (!module) return nullptr;
        const auto get = reinterpret_cast<const API* (*)(std::uint32_t)>(
            GetProcAddress(module, "SkyBridge_RequestAPI"));
        const auto* api = get ? get(AbiVersion) : nullptr;
        return api && api->abiVersion == AbiVersion && api->structSize >= sizeof(API) ? api : nullptr;
    }
}
