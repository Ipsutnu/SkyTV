    namespace OnlineTV
    {
        using Clock = std::chrono::steady_clock;
        using namespace std::chrono_literals;
        constexpr auto digits = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_"sv;
        constexpr unsigned Video = 13, Playback = 14, Control = 15;
        enum ControlType : unsigned { Close = 1, Space, Model, Hello, Grant, Intent, Exterior };
        constexpr unsigned GrantSignal = 12, GrantAck = 1, GrantRemove = 2, PlaybackAck = 3, SnapshotRequest = 4, DiscoveryProbe = 5;
        using Priority = SkyBridge::Priority;
        constexpr auto opcodeMask = 7ull << 32;
        constexpr auto op = [](unsigned code) { return std::uint64_t(code) << 32; };
        constexpr std::array receiveRules{
            SkyBridge::ReceiveRule{GrantSignal, Priority::Discovery, SkyBridge::PayloadMask, op(DiscoveryProbe), 1},
            SkyBridge::ReceiveRule{GrantSignal, Priority::Critical, opcodeMask, op(GrantAck)},
            SkyBridge::ReceiveRule{GrantSignal, Priority::Critical, opcodeMask, op(GrantRemove)},
            SkyBridge::ReceiveRule{GrantSignal, Priority::Critical, opcodeMask, op(PlaybackAck)},
            SkyBridge::ReceiveRule{GrantSignal, Priority::Discovery, opcodeMask, op(SnapshotRequest)},
            SkyBridge::ReceiveRule{Control, Priority::Critical, opcodeMask, op(Close)},
            SkyBridge::ReceiveRule{Control, Priority::Critical, opcodeMask, op(Grant)},
            SkyBridge::ReceiveRule{Control, Priority::Critical, opcodeMask, op(Intent)},
            SkyBridge::ReceiveRule{Control, Priority::Discovery, opcodeMask, op(Hello)},
            SkyBridge::ReceiveRule{Playback, Priority::Critical, 1ull << 28, 1ull << 28},
            SkyBridge::ReceiveRule{Video, Priority::Normal},
            SkyBridge::ReceiveRule{Playback, Priority::Normal}
        };
        SkyBridge::ChannelHandle channel{};
        std::size_t nextReceiveRule{};
        Clock::time_point nextBridgeActivity{};

        const SkyBridge::API* ConnectBridge()
        {
            const auto* api = SkyBridge::Get();
            if (!api) return nullptr;
            if (!channel) channel = api->registerChannel(SkyBridge::TVChannel, "skybridge.private.skytv");
            if (!channel) return nullptr;
            while (nextReceiveRule < receiveRules.size()) {
                if (!api->addReceiveRule(channel, &receiveRules[nextReceiveRule])) return nullptr;
                ++nextReceiveRule;
            }
            return api;
        }

        constexpr std::uint32_t ackTokenMask = 0x1fffffffu;
        struct Remote {
            std::array<float, 12> geometry{};
            unsigned received{}, model{}, revision{}, chunks{};
            RE::FormID space{};
            std::array<std::uint32_t, 3> encoded{};
            Clock::time_point seen{}, sampled{}, shellRetry{}, grantExpires{}, nextSnapshotRequest{}, nextApply{}, nextLoad{};
            unsigned browserSlot{};
            bool automatic{};
            std::string appliedVideo;
            unsigned appliedRevision{};
            double seconds{};
            bool autoPowerConsidered{}, hasVideo{}, paused{true}, powered{}, hidden{}, exterior{}, spaceKnown{}, modelKnown{}, granted{}, fullscreen{};
            RE::ObjectRefHandle shell;
        };
        std::unordered_map<std::uint64_t, Remote> remotes;
        std::unordered_map<RE::FormID, std::pair<std::uint32_t, Clock::time_point>> peers;
        std::uint64_t watching{}, aimed{};
        struct Controller {
            RE::FormID actor{};
            Remote incoming;
            std::array<std::uint32_t, 4> chunks{};
            unsigned base{};
            std::uint32_t header{};
            bool selection{}, handled{}, ackPending{};
            Clock::time_point confirmedAt{};
        };
        std::map<std::uint32_t, Controller> controllers;
        struct Revocation {
            Clock::time_point next, expires;
        };
        std::map<std::uint32_t, Revocation> removedControllers;
        Clock::time_point lastControllerAction{};
        std::uint32_t session{}, closing{}, token{};
        RE::FormID aimedAt{};
        unsigned grantCursor{};
        Clock::time_point nextGrant{}, nextAck{};
        unsigned snapshotPart{}, revision{}, closeCopies{}, burstParts{};
        bool snapshotPending{};
        unsigned discoveryProbes{};
        Clock::time_point nextDiscoveryProbe{}, lastDiscoveryReply{};
        Clock::time_point nextSnapshot{};
        std::unordered_map<RE::FormID, std::uint32_t> audience;
        std::string video;
        std::uint64_t sourceSession{};
        unsigned sourceRevision{}, sourcePart{}, sourceAttempts{};
        Clock::time_point nextProposal{};
        RE::FormID announcementCell{};
        Remote shared;
        std::string sharedId;
        std::optional<Browser::Playback> proposal;
        bool proposalSelection{};
        unsigned proposalBase{};
        bool applySharedVideo{};
        Browser::Playback lastSent;
        Clock::time_point lastPlayback{}, holdLocalUntil{};
        bool lastPower{};
        Clock::time_point nextHello{}, nextApply{}, nextLoad{}, lastAim{};
        std::optional<ModelPose> pose;
        unsigned FocusSlot()
        {
            if (const auto it = remotes.find(watching); it != remotes.end()) return it->second.browserSlot;
            return 0;
        }

        bool StartWatching(Remote& remote, bool automatic = false)
        {
            if (remote.browserSlot) return true;
            std::array<bool, Browser::SlotCount> used{};
            for (const auto& [_, entry] : remotes) used[entry.browserSlot] = true;
            const auto count = std::count(used.begin() + 1, used.end(), true);
            if (count + (screenCell && powered ? 1 : 0) >= 3) return false;
            remote.browserSlot = static_cast<unsigned>(std::find(used.begin() + 1, used.end(), false) - used.begin());
            remote.automatic = automatic;
            remote.autoPowerConsidered = true;
            remote.nextApply = remote.nextLoad = {};
            remote.appliedVideo.clear();
            remote.appliedRevision = 0;
            Browser::UseSlot page(remote.browserSlot);
            Browser::SetPresentation(remote.browserSlot, false, false);
            Browser::Start();
            if (!automatic && !remoteStartMuted && audioSlot < 0) audioSlot = int(remote.browserSlot);
            return true;
        }
        void CloseHost();
        void Placed(const ModelPose* placed)
        {
            CloseHost();
            discoveryProbes = 2;
            nextDiscoveryProbe = nextHello = {};
            if (placed) pose = *placed;
            if (const auto* api = ConnectBridge(); api && api->status() != SkyBridge::Status::Active)
                api->requestEnableForSend();
        }

        std::uint32_t Random(unsigned limit)
        {
            static std::mt19937 generator(std::random_device{}());
            return std::uniform_int_distribution<unsigned>(2, limit)(generator);
        }
        std::uint64_t Key(const SkyBridge::ReceivedPacket& p)
        {
            return (std::uint64_t(p.actor) << 16) | p.session;
        }
        void DeleteShell(Remote& remote)
        {
            if (const auto ref = remote.shell.get()) {
                ref->Disable();
                ref->SetDelete(true);
            }
            remote.shell = {};
        }
        std::optional<Quad> Panel(const Remote& remote);

        void ClearFocus()
        {
            watching = sourceSession = 0;
            proposal.reset();
        }

        void StopWatching(std::uint64_t key)
        {
            if (watching == key) StopTV();
            if (auto it = remotes.find(key); it != remotes.end() && it->second.browserSlot) {
                auto& slot = it->second.browserSlot;
                if (audioSlot == int(slot)) audioSlot = -1;
                Browser::Suspend(slot);
                slot = 0;
            }
        }

        void MakeRoomForOwner(const RE::NiPoint3& listener)
        {
            const auto count = std::ranges::count_if(remotes, [](const auto& entry) { return entry.second.browserSlot != 0; });
            if (count < 3) return;
            std::uint64_t evict{};
            std::tuple<bool, float> priority{false, -1.f};
            for (const auto& [key, remote] : remotes) {
                if (!remote.browserSlot) continue;
                const auto panel = Panel(remote);
                const auto distance = panel ? ((*panel)[0] - listener).Length() : hostReach;
                const auto candidate = std::tuple{remote.automatic, distance};
                if (candidate > priority) {
                    evict = key;
                    priority = candidate;
                }
            }
            StopWatching(evict);
        }
        void CloseHost()
        {
            if (session) {
                closing = session;
                closeCopies = 3;
            }
            session = snapshotPart = grantCursor = 0;
            snapshotPending = false;
            discoveryProbes = 0;
            nextSnapshot = {};
            audience.clear();
            controllers.clear();
            removedControllers.clear();
            nextGrant = lastControllerAction = {};
            shared = {};
            sharedId.clear();
            applySharedVideo = false;
            video.clear();
            burstParts = 0;
            lastPlayback = {};
            pose.reset();
        }
        void Reset()
        {
            for (auto& [key, remote] : remotes) {
                StopWatching(key);
                DeleteShell(remote);
            }
            remotes.clear();
            peers.clear();
            CloseHost();
            closing = closeCopies = 0;
            aimed = aimedAt = announcementCell = 0;
            nextHello = {};
            nextBridgeActivity = {};
            if (const auto* api = ConnectBridge()) api->clear(channel, 0);
        }
        bool ValidVideo(std::string_view id)
        {
            return id.size() == 11 && id.find_first_not_of(digits) == std::string_view::npos;
        }
        std::string Decode(const std::array<std::uint32_t, 3>& encoded)
        {
            std::string id;
            for (unsigned i = 0; i < 11; ++i)
                id += digits[(encoded[i / 5] >> ((i % 5) * 6)) & 63];
            return id;
        }
        std::string Decode(const Remote& remote)
        {
            return remote.chunks == 7 ? Decode(remote.encoded) : std::string{};
        }
        std::uint32_t Encode(std::string_view id, unsigned part)
        {
            std::uint32_t result{};
            for (unsigned i = 0; i < 5 && part * 5 + i < id.size(); ++i)
                result |= std::uint32_t(digits.find(id[part * 5 + i])) << (i * 6);
            return result;
        }
        void Sync(std::string_view id, double seconds, bool paused, bool force = false)
        {
            Json::Value params;
            params["expression"] = std::format("globalThis.__skytvSync?.('{}',{},{},{})", id, seconds, paused, force);
            Browser::Request("Runtime.evaluate", std::move(params));
        }
        std::optional<Quad> Panel(const Remote& remote)
        {
            const auto required = remote.model ? 127u : 4095u;
            if (!remote.spaceKnown || !remote.modelKnown || (remote.received & required) != required) return {};
            const auto& f = remote.geometry;
            Quad quad;
            if (remote.model) {
                if (remote.model > models.size() || f[6] < .25f || f[6] > 8.f) return {};
                RE::NiMatrix3 rotation;
                rotation.EulerAnglesToAxesZXY({f[3], f[4], f[5]});
                for (unsigned i = 0; i < 4; ++i)
                    quad[i] = Point{f[0],f[1],f[2]} + rotation * (models[remote.model - 1].aperture[i] * f[6]);
            } else {
                for (unsigned i = 0; i < 4; ++i) quad[i] = {f[3*i],f[3*i+1],f[3*i+2]};
            }
            if ((quad[1] - quad[0]).Cross(quad[3] - quad[0]).Length() <= 1) return {};
            for (const auto& corner : quad)
                if ((corner - quad[0]).Length() > 4096) return {};
            return quad;
        }
        bool CanBroadcast()
        {
            const auto remote = remotes.find(watching);
            return remote != remotes.end() && remote->second.granted;
        }

        void ReadPlayback(Remote& remote, unsigned kind, unsigned revision, std::uint32_t value,
            Clock::time_point now)
        {
            if (remote.revision != revision) {
                remote.revision = revision;
                remote.chunks = 0;
                remote.sampled = {};
            }
            if (kind == Video) {
                const auto part = value >> 30;
                if (part < 3) {
                    remote.encoded[part] = value & 0x3fffffff;
                    remote.chunks |= 1u << part;
                }
            } else {
                remote.seconds = (value & 0x07ffffff) / 4.0;
                remote.fullscreen = (value & (1u << 27)) != 0;
                remote.paused = !(value & (1u << 29));
                remote.powered = (value & (1u << 30)) != 0;
                remote.sampled = now;
                remote.hasVideo = (value & (1u << 31)) != 0;
                if (!remote.hasVideo) remote.chunks = 0;
            }
        }

        std::uint32_t PlaybackState(const Browser::Playback& sample, bool on)
        {
            const auto seconds = std::isfinite(sample.seconds) ? std::clamp(sample.seconds, 0.0, 10000000.0) : 0.0;
            return unsigned(seconds * 4) | (unsigned(sample.fullscreen) << 27) |
                (unsigned(!sample.paused) << 29) | (unsigned(on) << 30) |
                (unsigned(!sample.video.empty()) << 31);
        }

        void Follow(const Remote& remote, std::string_view id, Clock::time_point now, Clock::time_point& load)
        {
            if (remote.sampled == Clock::time_point{} || id.empty()) return;
            const auto current = Browser::CurrentPlayback();
            if (current.video != id) {
                if (now >= load) {
                    Browser::Navigate("https://www.youtube.com/watch?v=" + std::string(id));
                    load = now + 5s;
                }
                return;
            }
            if (current.fullscreen != remote.fullscreen) {
                Json::Value params;
                params["expression"] = remote.fullscreen ? "globalThis.__skytvFullscreen?.(true)" :
                    "globalThis.__skytvFullscreen?.(false)";
                Browser::Request("Runtime.evaluate", params);
            }
            const auto delta = std::chrono::duration<double>(now - remote.sampled).count();
            Sync(id, remote.seconds + (remote.paused ? 0.0 : delta), remote.paused || !remote.powered);
        }

        void Commit(const Browser::Playback& sample, Clock::time_point now)
        {
            if (!ValidVideo(sample.video)) return;
            sharedId = sample.video;
            shared.seconds = sample.seconds;
            shared.paused = sample.paused;
            shared.fullscreen = sample.fullscreen;
            shared.powered = true;
            shared.sampled = now;
        }

        void Receive(const SkyBridge::API& api, const SkyBridge::ReceivedPacket& p, Clock::time_point now)
        {
            const auto code = p.kind == Control ? unsigned(p.data >> 32) : 0;
            const auto value = std::uint32_t(p.data);
            if (code == Hello) {
                if (!value) return;
                std::erase_if(peers, [&](const auto& peer) {
                    return peer.first != p.actor && peer.second.first == value &&
                        (!controllers.contains(value) || controllers.at(value).actor != peer.first);
                });
                if (peers.size() >= 64 && !peers.contains(p.actor)) return;
                peers[p.actor] = {value, now};
                return;
            }
            const auto packetRevision = unsigned(p.data >> 32);
            if (p.kind == GrantSignal && packetRevision == DiscoveryProbe) {
                if (now - lastDiscoveryReply >= 3s) {
                    lastDiscoveryReply = now;
                    const auto jitter = std::chrono::milliseconds((token ? token : Random(0xffffffffu)) % 450);
                    nextHello = std::min(nextHello, now + jitter);
                }
                return;
            }
            if (p.kind == GrantSignal && packetRevision == SnapshotRequest) {
                const auto peer = peers.find(p.actor);
                if (session && p.session == session && peer != peers.end() && peer->second.first == value &&
                    audience.contains(p.actor) && now >= nextSnapshot) {
                    snapshotPending = true;
                }
                return;
            }
            if (p.kind == GrantSignal && packetRevision == PlaybackAck) {
                if (watching && sourceSession == watching && Key(p) == watching && proposal && sourceAttempts > 0 &&
                    (value & ackTokenMask) == (token & ackTokenMask) && (value >> 29) == sourceRevision) {
                    proposal.reset();
                    api.markActivity(channel);
                    holdLocalUntil = now + 2s;
                    SKSE::log::debug("SkyTV controller playback acknowledged");
                }
                return;
            }
            const auto controllerFor = [&]() -> Controller* {
                if (!session || p.session != session) return nullptr;
                const auto peer = peers.find(p.actor);
                if (peer == peers.end()) return nullptr;
                const auto it = controllers.find(peer->second.first);
                return it != controllers.end() && it->second.actor == p.actor ? &it->second : nullptr;
            };
            if (p.kind == GrantSignal && packetRevision == GrantAck) {
                if (auto* controller = controllerFor(); controller && peers.at(p.actor).first == value) {
                    controller->confirmedAt = now;
                    api.markActivity(channel);
                }
                return;
            }
            const bool sourcePacket = p.kind == Playback && (value & (1u << 28));
            const bool sourceChunk = p.kind == Control && code == Intent;
            if (sourcePacket || sourceChunk) {
                auto* controller = controllerFor();
                if (!controller) return;
                auto& incoming = controller->incoming;
                if (sourceChunk) {
                    const auto part = value >> 30;
                    if (incoming.sampled != Clock::time_point{} && now - incoming.sampled < 20s &&
                        ((value >> 24) & 7) == incoming.revision && !controller->handled) {
                        controller->chunks[part] = value & 0x3ffff;
                        incoming.chunks |= 1u << part;
                    }
                } else if (packetRevision < 8) {
                    if (incoming.sampled != Clock::time_point{} && now - incoming.sampled < 20s &&
                        incoming.revision == packetRevision && controller->header == value) {
                        if (controller->handled) controller->ackPending = true;
                        return;
                    }
                    controller->handled = controller->ackPending = false;
                    controller->header = value;
                    controller->base = (value >> 24) & 7;
                    controller->selection = (value & (1u << 30)) != 0;
                    incoming.chunks = 0;
                    ReadPlayback(incoming, Playback, packetRevision, value & ~(7u << 24), now);
                }
                return;
            }
            if (p.kind == Control && code == 0) return;
            const auto key = Key(p);
            if (code == Close) {
                StopWatching(key);
                if (auto it = remotes.find(key); it != remotes.end()) {
                    DeleteShell(it->second);
                    remotes.erase(it);
                }
                return;
            }
            if (remotes.size() >= 32 && !remotes.contains(key)) return;
            auto [entry, newRemote] = remotes.try_emplace(key);
            auto& remote = entry->second;
            if (newRemote) remote.nextSnapshotRequest = now + 4s;
            remote.seen = now;
            if (p.kind == GrantSignal && packetRevision == GrantRemove) {
                if (token && value == token) remote.granted = false;
            } else if (p.kind <= 12 && packetRevision == 0) {
                const auto f = std::bit_cast<float>(value);
                if (std::isfinite(f) && std::abs(f) < 10000000.f) {
                    remote.geometry[p.kind - 1] = f;
                    remote.received |= 1u << (p.kind - 1);
                }
            } else if (code == Space || code == Exterior) {
                remote.space = value;
                remote.exterior = code == Exterior;
                remote.spaceKnown = true;
            } else if (code == Model && value <= models.size()) {
                remote.model = value;
                remote.modelKnown = true;
            } else if (code == Grant) {
                if (!value) remote.granted = false;
                else if (token && value == token) {
                    if (!remote.granted) nextAck = {};
                    remote.granted = true;
                    remote.grantExpires = now + 180s;
                }
            } else if (p.kind == Video || p.kind == Playback) {
                ReadPlayback(remote, p.kind, packetRevision, value, now);
                if (p.kind == Playback && (remote.powered || remote.browserSlot))
                    api.markActivity(channel);
            }
        }
        bool InSpace(const Remote& remote, RE::PlayerCharacter& player)
        {
            return remote.spaceKnown && remote.space == (remote.exterior ?
                ExteriorWorld(player) : player.GetParentCell()->GetFormID());
        }
        struct ControllerMenuEntry {
            std::uint32_t token{};
            std::string name;
            bool online{}, confirmed{};
            RE::FormID actor{};
            bool rebind{};
        };
        struct ControllerMenu {
            std::uint32_t session{}, targetToken{};
            std::string target{"none"};
            bool targetWaiting{}, targetRebind{};
            RE::FormID targetActor{};
            std::vector<ControllerMenuEntry> authorized, nearby;
        };
        std::mutex controllerMenuMutex;
        ControllerMenu controllerMenu;

        void PublishControllerMenu()
        {
            ControllerMenu snapshot;
            snapshot.session = session;
            const auto now = Clock::now();
            const auto name = [](RE::FormID id) {
                const auto* actor = RE::TESForm::LookupByID<RE::Actor>(id);
                const auto* label = actor ? actor->GetName() : nullptr;
                return label && *label ? std::format("{} [{:08X}]", label, id) : std::format("{:08X}", id);
            };
            if (session) {
                if (aimedAt) {
                    snapshot.target = name(aimedAt);
                    const auto peer = peers.find(aimedAt);
                    snapshot.targetWaiting = peer == peers.end();
                    if (peer != peers.end()) {
                        const auto controller = controllers.find(peer->second.first);
                        snapshot.targetActor = aimedAt;
                        snapshot.targetRebind = controller != controllers.end() && controller->second.actor != aimedAt;
                        if (controller == controllers.end() || snapshot.targetRebind)
                            snapshot.targetToken = peer->second.first;
                    }
                }
                for (const auto& [key, entry] : controllers) {
                    const auto peer = peers.find(entry.actor);
                    const bool online = peer != peers.end() && peer->second.first == key;
                    snapshot.authorized.push_back({key, name(entry.actor), online, now - entry.confirmedAt < 45s});
                }
                for (const auto& [id, peer] : peers) {
                    const auto controller = controllers.find(peer.first);
                    const bool rebind = controller != controllers.end() && controller->second.actor != id;
                    if (controller == controllers.end() || rebind)
                        snapshot.nearby.push_back({peer.first, name(id), false, false, id, rebind});
                }
            }
            std::scoped_lock lock(controllerMenuMutex);
            controllerMenu = std::move(snapshot);
        }

        ControllerMenu ReadControllerMenu()
        {
            std::scoped_lock lock(controllerMenuMutex);
            return controllerMenu;
        }

        void QueueControllerChange(std::uint32_t tvSession, std::uint32_t key, bool allow, RE::FormID actor = 0)
        {
            SKSE::GetTaskInterface()->AddTask([=] {
                if (!session || session != tvSession) return;
                if (allow) {
                    const auto peer = peers.find(actor);
                    if (peer == peers.end() || peer->second.first != key) return;
                    auto controller = controllers.find(key);
                    if (controller == controllers.end() && controllers.size() >= 4) return;
                    if (controller != controllers.end() && controller->second.actor == actor) return;
                    if (controller != controllers.end()) peers.erase(controller->second.actor);
                    removedControllers.erase(key);
                    controller = controllers.insert_or_assign(key, Controller{actor}).first;
                    grantCursor = static_cast<unsigned>(std::distance(controllers.begin(), controller));
                    nextGrant = {};
                } else if (controllers.erase(key)) {
                    const auto now = Clock::now();
                    removedControllers[key] = {now, now + 180s};
                }
                PublishControllerMenu();
            });
        }

        void Tick(RE::PlayerCharacter& player, bool local)
        {
            const auto now = Clock::now();
            const auto cell = player.GetParentCell()->GetFormID();
            if (cell != announcementCell) {
                announcementCell = cell;
                nextHello = {};
            }
            const auto* api = ConnectBridge();
            if (!api) return;
            SkyBridge::ReceivedPacket p;
            while (api->receive(channel, &p)) Receive(*api, p, now);
            std::erase_if(peers, [&](const auto& peer) { return now - peer.second.second > 60s; });
            std::uint64_t requestSnapshot{}, autoPowerCandidate{};
            float autoPowerDistance = hostReach;
            for (auto it = remotes.begin(); it != remotes.end();) {
                auto& remote = it->second;
                if (now >= remote.grantExpires) remote.granted = false;
                const auto actor = RE::TESForm::LookupByID<RE::Actor>(RE::FormID(it->first >> 16));
                const auto panel = Panel(remote);
                const bool inSpace = remote.spaceKnown && remote.space == (remote.exterior ?
                    ExteriorWorld(player) : player.GetParentCell()->GetFormID());
                const bool hostFar = panel && actor && inSpace &&
                    (actor->GetPosition() - (*panel)[0]).Length() > hostReach + 250;
                if (now - remote.seen > 20s || hostFar) {
                    StopWatching(it->first);
                    DeleteShell(remote);
                    it = remotes.erase(it);
                    continue;
                }
                if (panel && inSpace) {
                    const auto center = ((*panel)[0] + (*panel)[2]) * .5f;
                    api->setSessionPosition(channel, unsigned(it->first & 65535), RE::FormID(it->first >> 16),
                        center.x, center.y, center.z);
                }
                if (!requestSnapshot && now >= remote.nextSnapshotRequest &&
                    (!remote.spaceKnown || inSpace) && (!panel || remote.sampled == Clock::time_point{} ||
                    (remote.hasVideo && remote.chunks != 7))) {
                    requestSnapshot = it->first;
                }
                const bool visible = inSpace && panel && !remote.hidden &&
                    (player.GetPosition() - (*panel)[0]).Length() < hostReach;
                if (!visible) {
                    StopWatching(it->first);
                    DeleteShell(remote);

                } else if (remote.model && !remote.shell && now >= remote.shellRetry) {
                    remote.shellRetry = now + 2s;
                    const auto& f = remote.geometry;
                    auto* data = RE::TESDataHandler::GetSingleton();
                    auto* form = data ? data->LookupForm<RE::TESObjectSTAT>(firstModel + remote.model - 1, modelsPlugin) : nullptr;
                    if (form) {
                        remote.shell = data->CreateReferenceAtLocation(form, {f[0],f[1],f[2]}, {f[3],f[4],f[5]},
                            player.GetParentCell(), player.GetWorldspace(), nullptr, nullptr, {}, false, true);
                        if (const auto ref = remote.shell.get()) {
                            ref->SetTemporary();
                            ref->SetScale(f[6]);
                            if (ref->IsDisabled()) ref->Enable(false);
                            SKSE::log::debug("SkyTV remote model: spawned session={} model={} form={:08X}",
                                it->first, remote.model, ref->GetFormID());
                        }
                    }
                }
                if (visible && !remote.autoPowerConsidered &&
                    remote.powered && remote.hasVideo && remote.chunks == 7) {
                    const auto distance = (player.GetPosition() - ((*panel)[0] + (*panel)[2]) * .5f).Length();
                    if (distance < autoPowerDistance) {
                        autoPowerCandidate = it->first;
                        autoPowerDistance = distance;
                    }
                }
                ++it;
            }
            if (remoteAutoPower && autoPowerCandidate &&
                std::ranges::none_of(remotes, [](const auto& entry) { return entry.second.browserSlot != 0; }))
                StartWatching(remotes.at(autoPowerCandidate), true);
            if (local) {
                if (!session && (screen || pose)) session = Random(65535);
                if (session) api->setSessionPosition(channel, session, 0, screenAnchor.x, screenAnchor.y, screenAnchor.z);
            } else if (session) CloseHost();

            if (session) {
                const auto nearby = [&](RE::FormID id) {
                    const auto* actor = RE::TESForm::LookupByID<RE::Actor>(id);
                    return actor && actor->Get3D() && (screenWorld ? ExteriorWorld(*actor) == screenWorld :
                        actor->GetParentCell() == player.GetParentCell()) &&
                        (actor->GetPosition() - player.GetPosition()).Length() <= hostReach &&
                        (actor->GetPosition() - screenAnchor).Length() <= hostReach;
                };
                std::erase_if(audience, [&](const auto& entry) {
                    const auto peer = peers.find(entry.first);
                    return peer == peers.end() || peer->second.first != entry.second || !nearby(entry.first);
                });
                for (const auto& [id, peer] : peers) {
                    if (audience.contains(id) || !nearby(id)) continue;
                    audience.emplace(id, peer.first);
                    snapshotPending = true;
                    nextGrant = {};
                }
                if (audience.empty()) {
                    snapshotPending = false;
                    snapshotPart = 0;
                }
            }

            if (sourceSession && (!guestMode || sourceSession != watching || !CanBroadcast())) {
                sourceSession = 0;
                proposal.reset();
                nextLoad = {};
            }
            if (guestMode && CanBroadcast() && !sourceSession) {
                sourceSession = watching;
                proposal.reset();
                Browser::UseSlot page(FocusSlot());
                Browser::TakePlaybackAction();
            }
            Browser::UseSlot localPage(0);
            const auto action = Browser::TakePlaybackAction();
            if (local && action && action->ready && (action->video == sharedId || !action->paused)) {
                Commit(*action, now);
                lastControllerAction = now;
                for (auto& [_, controller] : controllers) {
                    if (controller.incoming.sampled != Clock::time_point{} && !controller.handled)
                        controller.handled = controller.ackPending = true;
                }
                nextApply = now + 750ms;
            } else if (local) {
                Controller* latest = nullptr;
                std::string selected;
                for (auto& [_, controller] : controllers) {
                    auto& incoming = controller.incoming;
                    if (incoming.chunks != 15) continue;
                    incoming.chunks = 0;
                    controller.handled = controller.ackPending = true;
                    if (incoming.sampled < lastControllerAction) continue;
                    std::string id;
                    for (unsigned i = 0; i < 11; ++i)
                        id += digits[(controller.chunks[i / 3] >> (6 * (i % 3))) & 63];
                    if (!ValidVideo(id) || (!controller.selection && (id != sharedId || controller.base != revision))) continue;
                    if (!latest || incoming.sampled >= latest->incoming.sampled) {
                        latest = &controller;
                        selected = std::move(id);
                    }
                }
                if (latest) {
                    const auto& incoming = latest->incoming;
                    lastControllerAction = incoming.sampled;
                    const auto elapsed = std::chrono::duration<double>(now - incoming.sampled).count();
                    applySharedVideo = Browser::CurrentPlayback().video != selected;
                    Commit({selected, incoming.seconds + (incoming.paused ? 0.0 : elapsed),
                        incoming.paused, true, incoming.fullscreen}, now);
                    nextApply = nextLoad = {};
                }
            }
            if (sourceSession) {
                const auto& remote = remotes.at(watching);
                Browser::UseSlot remotePage(remote.browserSlot);
                const auto action = Browser::TakePlaybackAction();
                if (action && action->ready && ValidVideo(action->video)) {
                    const auto currentId = Decode(remote);
                    const bool updatingSelection = proposal && proposalSelection && proposal->video == action->video;
                    if (action->video == currentId || !action->paused || updatingSelection) {
                        proposal = action;
                        nextProposal = now;
                        sourceAttempts = 0;
                        proposalSelection = action->video != currentId;
                        proposalBase = remote.revision;
                        sourceRevision = (sourceRevision + 1) & 7;
                        sourcePart = 0;
                    }
                }
            }

            if (local && powered && now >= nextApply) {
                nextApply = now + 750ms;
                const auto current = Browser::CurrentPlayback();
                if (sharedId.empty() && current.ready && powered) Commit(current, now);
                if (applySharedVideo || current.video == sharedId) {
                    Follow(shared, sharedId, now, nextLoad);
                    if (current.video == sharedId) applySharedVideo = false;
                }
            }
            for (auto& [key, remote] : remotes) {
                if (!remote.browserSlot || now < remote.nextApply) continue;
                remote.nextApply = now + 750ms;
                Browser::UseSlot page(remote.browserSlot);
                const auto current = Browser::CurrentPlayback();
                const auto id = Decode(remote);
                const bool newVideo = !id.empty() && (remote.appliedVideo != id || remote.appliedRevision != remote.revision);
                if (sourceSession != key || (!proposal && now >= holdLocalUntil && (newVideo || current.video == id))) {
                    Follow(remote, id, now, remote.nextLoad);
                    if (remote.sampled != Clock::time_point{} && !id.empty()) {
                        remote.appliedVideo = id;
                        remote.appliedRevision = remote.revision;
                    }
                }
            }
            if (api->status() != SkyBridge::Status::Active) return;
            if (now >= nextBridgeActivity && ((session && powered && !sharedId.empty()) ||
                std::ranges::any_of(remotes, [](const auto& entry) {
                    return entry.second.browserSlot && entry.second.powered;
                }))) {
                api->markActivity(channel);
                nextBridgeActivity = now + 1s;
            }
            if (!api->ready(channel)) return;
            if (!token) token = Random(0xffffffffu);
            auto send = [&](unsigned kind, std::uint32_t id, std::uint64_t data, RE::FormID distanceActor = 0) {
                const auto rule = std::ranges::find_if(receiveRules, [&](const auto& entry) {
                    return entry.kind == kind && (data & entry.mask) == entry.value;
                });
                const SkyBridge::Message message{kind, id, data};
                const SkyBridge::SendOptions options{rule != receiveRules.end() ? rule->priority :
                    (kind <= 12 ? Priority::Discovery : Priority::Normal), distanceActor};
                return api->send(channel, &message, &options) == SkyBridge::SendResult::Queued;
            };
            auto control = [&](unsigned type, std::uint32_t id, std::uint32_t data, RE::FormID distanceActor = 0) {
                return send(Control, id, op(type) | data, distanceActor);
            };
            if (closeCopies) {
                if (control(Close, closing, 0)) --closeCopies;
                return;
            }
            if (session && discoveryProbes && now >= nextDiscoveryProbe) {
                if (send(GrantSignal, session, std::uint64_t(DiscoveryProbe) << 32)) {
                    --discoveryProbes;
                    nextDiscoveryProbe = now + 2s;
                }
                return;
            }
            if (now >= nextHello) {
                if (control(Hello, 1, token)) nextHello = now + (audience.empty() && peers.empty() && !watching ? 8s : 4s);
                return;
            }
            if (proposal && sourceAttempts >= 3 && now >= nextProposal) {
                proposal.reset();
                holdLocalUntil = {};
                SKSE::log::debug("SkyTV controller playback timed out waiting for acknowledgment");
            }
            if (sourceSession && proposal && now >= nextProposal) {
                const auto id = unsigned(sourceSession & 65535);
                bool sent{};
                if (sourcePart == 0) {
                    const auto state = (PlaybackState(*proposal, proposalSelection) & ~(7u << 24)) |
                        (proposalBase << 24) | (1u << 28);
                    sent = send(Playback, id, (std::uint64_t(sourceRevision) << 32) | state, RE::FormID(sourceSession >> 16));
                } else {
                    const auto part = sourcePart - 1;
                    sent = control(Intent, id, (part << 30) | (sourceRevision << 24) |
                        Encode(proposal->video.substr(part * 3, 3), 0), RE::FormID(sourceSession >> 16));
                }
                if (sent && ++sourcePart == 5) {
                    sourcePart = 0;
                    ++sourceAttempts;
                    nextProposal = now + (sourceAttempts >= 3 ? 2500ms : 1200ms);
                }
                return;
            }
            if (requestSnapshot) {
                if (send(GrantSignal, unsigned(requestSnapshot & 65535), (std::uint64_t(SnapshotRequest) << 32) | token, RE::FormID(requestSnapshot >> 16)))
                    remotes.at(requestSnapshot).nextSnapshotRequest = now + 12s;
                return;
            }
            if (CanBroadcast() && now >= nextAck) {
                if (send(GrantSignal, unsigned(watching & 65535), (std::uint64_t(GrantAck) << 32) | token, RE::FormID(watching >> 16)))
                    nextAck = now + 15s;
                return;
            }
            if (!session || audience.empty()) return;
            for (auto& [key, controller] : controllers) {
                if (!controller.ackPending) continue;
                const auto ack = (key & ackTokenMask) | (controller.incoming.revision << 29);
                if (send(GrantSignal, session, (std::uint64_t(PlaybackAck) << 32) | ack, controller.actor))
                    controller.ackPending = false;
                return;
            }
            std::erase_if(removedControllers, [&](const auto& entry) { return now >= entry.second.expires; });
            for (auto& [key, removed] : removedControllers) {
                if (now < removed.next || std::ranges::none_of(audience, [&](const auto& peer) { return peer.second == key; }))
                    continue;
                if (send(GrantSignal, session, (std::uint64_t(GrantRemove) << 32) | key))
                    removed.next = now + 8s;
                return;
            }
            if (now >= nextGrant) {
                for (std::size_t n = 0; n < controllers.size(); ++n) {
                    auto it = controllers.begin();
                    std::advance(it, grantCursor % controllers.size());
                    ++grantCursor;
                    const auto peer = audience.find(it->second.actor);
                    if (peer == audience.end() || peer->second != it->first) continue;
                    if (control(Grant, session, it->first, it->second.actor)) nextGrant = now + 10s;
                    return;
                }
            }
            const auto elapsedShared = std::chrono::duration<double>(now - shared.sampled).count();
            const Browser::Playback sample{sharedId,
                shared.seconds + (!sharedId.empty() && !shared.paused ? elapsedShared : 0.0),
                shared.paused, !sharedId.empty(), shared.fullscreen};
            auto id = sample.video;
            if (!ValidVideo(id)) id.clear();
            if (id != video) {
                revision = (revision + 1) & 7;
                video = std::move(id);
                burstParts = video.empty() ? 0 : 3;
            }
            auto sendPlayback = [&] {
                const auto state = PlaybackState(sample, powered);
                if (send(Playback, session, (std::uint64_t(revision) << 32) | state)) {
                    lastSent = sample;
                    lastPower = powered;
                    lastPlayback = now;
                }
            };
            auto sendPart = [&](unsigned part) {
                return send(Video, session, (std::uint64_t(revision) << 32) |
                    (std::uint64_t(part) << 30) | Encode(video, part));
            };
            if (burstParts) {
                if (sendPart(3 - burstParts)) --burstParts;
                return;
            }
            const auto elapsed = std::chrono::duration<double>(now - lastPlayback).count();
            const auto expected = lastSent.seconds + (lastSent.paused ? 0.0 : elapsed);
            if (lastSent.video != sample.video || lastSent.paused != sample.paused ||
                lastPower != powered || lastSent.fullscreen != sample.fullscreen || (lastPlayback != Clock::time_point{} && sample.ready &&
                    std::abs(expected - sample.seconds) > 2.5)) {
                sendPlayback();
                return;
            }
            if (snapshotPending && (pose || screen)) {
                bool sent{};
                if (snapshotPart == 0) {
                    sent = control(screenWorld ? Exterior : Space, session, screenWorld ? screenWorld : screenCell);
                } else if (snapshotPart == 1) {
                    sent = control(Model, session, modelIndex ? unsigned(*modelIndex + 1) : 0);
                } else {
                    std::array<float, 12> coordinates{};
                    if (pose) {
                        const auto& a = *pose;
                        coordinates = {a.position.x,a.position.y,a.position.z,a.angles.x,a.angles.y,a.angles.z,a.scale};
                    } else {
                        for (unsigned n = 0; n < 4; ++n) {
                            const auto& a = (*screen)[n];
                            coordinates[n*3] = a.x;
                            coordinates[n*3+1] = a.y;
                            coordinates[n*3+2] = a.z;
                        }
                    }
                    const auto part = snapshotPart - 2;
                    sent = send(part + 1, session, std::bit_cast<std::uint32_t>(coordinates[part]));
                }
                if (sent && ++snapshotPart == (pose ? 9u : 14u)) {
                    snapshotPending = false;
                    snapshotPart = 0;
                    nextSnapshot = now + 8s;
                    burstParts = video.empty() ? 0 : 3;
                    lastPlayback = {};
                }
                return;
            }
            if (now - lastPlayback >= (sample.paused || !powered || !sample.ready ? 12s : 5s)) sendPlayback();
        }
    }
