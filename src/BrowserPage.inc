        constexpr const char* pageScript = R"JS(
            (() => {
                globalThis.__skytvReport = value => console.info("SkyTV:" + value);
                const editable = e => !!e?.closest?.('textarea,input:not([type=button]):not([type=checkbox]):not([type=radio]):not([type=submit]):not([type=range]):not([type=file]):not([type=hidden]):not([type=color]):not([type=image]):not([type=reset]),[contenteditable]:not([contenteditable=false])');
                const report = (e, link) => globalThis.__skytvReport(JSON.stringify({editing:editable(e),link:link||''}));
                if (window === window.top) {
                    const player = () => document.getElementById('movie_player');
                    let expanded = false;
                    let userUntil = 0;
                    let syncUntil = 0;
                    let pendingSelection = false;
                    let endedVideo = '';
                    globalThis.__skytvSelectOnPlay = () => {
                        pendingSelection = true;
                        const v = player()?.querySelector('video');
                        if (videoId() && v && !v.paused && v.readyState >= 2 && !player()?.classList.contains('ad-showing')) {
                            pendingSelection = false;
                            reportPlayback(true);
                        }
                    };
                    const markUser = () => { userUntil = performance.now() + 5000; syncUntil = 0; };
                    for (const event of ['pointerdown', 'keydown']) {
                        document.addEventListener(event, e => {
                            if (e.isTrusted) markUser();
                        }, true);
                    }
                    let lastCrop = '';
                    const updateCrop = () => {
                        const rect = expanded && player()?.querySelector('video') && player().getBoundingClientRect();
                        const crop = rect && rect.width > 20 && rect.height > 20 ? [
                            Math.max(0, rect.left) / innerWidth, Math.max(0, rect.top) / innerHeight,
                            Math.min(innerWidth, rect.right) / innerWidth, Math.min(innerHeight, rect.bottom) / innerHeight
                        ] : null;
                        const value = JSON.stringify({crop});
                        if (value !== lastCrop) {
                            lastCrop = value;
                            globalThis.__skytvReport(value);
                        }
                    };
                    globalThis.__skytvFullscreen = async (desired) => {
                        const manual = desired === undefined;
                        if (manual) { markUser(); desired = !expanded; }
                        if (document.fullscreenElement) await document.exitFullscreen();
                        if (!player()?.querySelector('video')) return;
                        if (expanded === desired) return;
                        expanded = desired;
                        if (expanded) player().scrollIntoView({block: 'nearest'});
                        updateCrop();
                        if (manual) reportPlayback(true);
                    };
                    document.addEventListener('yt-navigate-start', () => {
                        pendingSelection = performance.now() < userUntil;
                        if (!endedVideo || pendingSelection) expanded = false;
                        updateCrop();
                    });
                    window.addEventListener('resize', updateCrop);
                    window.addEventListener('scroll', updateCrop, true);
                    document.addEventListener('click', e => {
                    setTimeout(reportFocus, 0);
                        if (!e.target.closest?.('#movie_player .ytp-fullscreen-button')) return;
                        e.preventDefault();
                        e.stopImmediatePropagation();
                        globalThis.__skytvFullscreen().catch(console.warn);
                    }, true);
                    let pausedByPower;
                    globalThis.__skytvPower = on => {
                        if (on) {
                            const video = pausedByPower;
                            pausedByPower = null;
                            if (video?.isConnected) video.play().catch(() => {});
                        } else {
                            const video = player()?.querySelector('video');
                            pausedByPower = video && !video.paused ? video : null;
                            video?.pause();
                        }
                    };
                    const videoId = () => {
                        const path = location.pathname.match(/^\/(?:shorts|live|embed)\/([\w-]{11})(?:\/|$)/);
                        return new URLSearchParams(location.search).get('v') || path?.[1] || '';
                    };
                    const reportPlayback = (action = false) => {
                        const id = videoId();
                        const v = player()?.querySelector('video');
                        const ad = !!player()?.classList.contains('ad-showing');
                        globalThis.__skytvReport(JSON.stringify({
                            action: action && !ad, sync: id, position: !ad && v && Number.isFinite(v.currentTime) ? v.currentTime : 0,
                            paused: ad || !v || v.paused, fullscreen: expanded, ready: !ad && !!v && v.readyState >= 1
                        }));
                    };
                    setInterval(reportPlayback, 500);
                    document.addEventListener('ended', e => {
                        const current = player();
                        const video = e.target;
                        if (video !== current?.querySelector('video') || current.classList.contains('ad-showing')) return;
                        const id = videoId();
                        if (!id) return;
                        endedVideo = id;
                        setTimeout(() => {
                            if (endedVideo !== id || videoId() !== id || !video.ended) return;
                            const current = player();
                            const toggle = current?.querySelector('.ytp-autonav-toggle-button');
                            if (toggle?.getAttribute('aria-checked') !== 'true') return;
                            const next = current.querySelector('.ytp-autonav-endscreen-upnext-play-button,.ytp-autonav-endscreen-upnext-button');
                            if (!next || next.matches(':disabled,[aria-disabled="true"]')) return;
                            const rect = next.getBoundingClientRect();
                            if (next.contains(document.elementFromPoint(rect.x + rect.width / 2, rect.y + rect.height / 2))) next.click();
                        }, 6500);
                    }, true);
                    for (const event of ['playing', 'pause', 'seeked']) {
                        document.addEventListener(event, e => {
                            const now = performance.now();
                            if (e.target !== player()?.querySelector('video')) return;
                            const id = videoId();
                            const contentPlaying = event === 'playing' && !player()?.classList.contains('ad-showing');
                            const chosen = contentPlaying && !!id && (pendingSelection || (endedVideo && endedVideo !== id));
                            if (contentPlaying) endedVideo = '';
                            if (chosen) pendingSelection = false;
                            if (chosen || (now < userUntil && now >= syncUntil)) reportPlayback(true);
                        }, true);
                    }
                    globalThis.__skytvSync = (id, seconds, paused, force) => {
                        const v = player()?.querySelector('video');
                        if (!v || v.readyState < 1 || player()?.classList.contains('ad-showing') ||
                            videoId() !== id) return;
                        if (v.ended && !force) return;
                        pendingSelection = false;
                        syncUntil = performance.now() + 700;
                        if (Math.abs(v.currentTime - seconds) > (force ? 0.5 : 1.5)) v.currentTime = seconds;
                        if (paused) v.pause();
                        else if (v.paused) v.play().catch(() => {});
                    };
        )JS" R"JS(
                    let audioGain = 1;
                    let roomLevel = .10;
                    let audioContext, impulse;
                    const audioNodes = new WeakMap();
                    const updateAudio = () => {
                        const v = player()?.querySelector('video');
                        if (!v) return;
                        if (!audioNodes.has(v) && v.currentSrc.startsWith('blob:')) {
                            try {
                                audioContext ||= new AudioContext();
                                if (!impulse) {
                                    const frames = Math.round(audioContext.sampleRate * .26);
                                    impulse = audioContext.createBuffer(2, frames, audioContext.sampleRate);
                                    for (let c = 0; c < 2; ++c) {
                                        const channel = impulse.getChannelData(c);
                                        for (let i = 0; i < frames; ++i)
                                            channel[i] = (Math.random() * 2 - 1) * Math.pow(1 - i / frames, 3);
                                    }
                                }
                                audioContext.resume().catch(() => {});
                                if (audioContext.state !== 'running') { v.volume = audioGain; return; }
                                v.volume = 1;
                                const wet = audioContext.createGain();
                                const dry = audioContext.createGain();
                                const room = audioContext.createConvolver();
                                room.buffer = impulse;
                                const source = audioContext.createMediaElementSource(v);
                                source.connect(dry).connect(audioContext.destination);
                                source.connect(room).connect(wet).connect(audioContext.destination);
                                audioNodes.set(v, {dry, wet});
                            } catch (_) {}
                        }
                        const nodes = audioNodes.get(v);
                        if (nodes) {
                            audioContext.resume().catch(() => {});
                            nodes.dry.gain.setTargetAtTime(audioGain, audioContext.currentTime, .04);
                            nodes.wet.gain.setTargetAtTime(audioGain * roomLevel, audioContext.currentTime, .04);
                        } else if (Math.abs(v.volume - audioGain) > .01) {
                            v.volume = audioGain;
                        }
                    };
                    globalThis.__skytvAudio = (gain, room) => {
                        audioGain = gain;
                        roomLevel = room;
                        updateAudio();
                    };
                    const media = (kind, v) => globalThis.__skytvReport(JSON.stringify({
                        media: kind, code: v.error?.code || 0, time: Math.floor(v.currentTime), ad: !!player()?.classList.contains("ad-showing"),
                        ready: v.readyState, network: v.networkState,
                        source: v.currentSrc.startsWith('blob:') ? 'blob' : v.currentSrc ? 'url' : 'empty',
                        playerState: Number.isInteger(player()?.getPlayerState?.()) ? player().getPlayerState() : -99,
                        overlayError: !!player()?.querySelector('.ytp-error:not([hidden])')?.getClientRects().length
                    }));
                    let adFilter = __SKYTV_AD_FILTER__;
                    const sponsoredCards = [
                        'ytd-ad-slot-renderer', 'ytd-promoted-sparkles-web-renderer',
                        'ytd-promoted-sparkles-text-search-renderer', 'ytd-display-ad-renderer',
                        'ytd-in-feed-ad-layout-renderer', 'ytd-action-companion-ad-renderer',
                        'ytd-companion-slot-renderer', 'yt-ad-metadata-view-model'
                    ].join(',');
                    const sponsoredStyle = document.createElement('style');
                    sponsoredStyle.textContent = sponsoredCards + '{ display: none !important; }';
                    (document.head || document.documentElement).append(sponsoredStyle);
                    sponsoredStyle.disabled = !adFilter;
                    for (const type of ['click', 'auxclick', 'submit']) {
                        document.addEventListener(type, event => {
                            if (event.composedPath().some(node => node.matches?.(sponsoredCards))) {
                                event.preventDefault();
                                event.stopImmediatePropagation();
                            }
                        }, true);
                    }
                    let accelerated;
                    let lastSkip;
                    let hidingAd = false;
                    let lastSkipAt = -Infinity;
                    const restoreAdSettings = () => {
                        if (!accelerated) return;
                        const {video, muted, rate} = accelerated;
                        if (video.playbackRate === 8) video.playbackRate = rate;
                        if (video.muted) video.muted = muted;
                        accelerated = null;
                    };
                    const updateAd = () => {
                        const current = player();
                        const video = current?.querySelector('video');
                        const shouldHide = adFilter && !!current?.classList.contains('ad-showing');
                        if (shouldHide !== hidingAd) {
                            hidingAd = shouldHide;
                            globalThis.__skytvReport(JSON.stringify({hideAd:shouldHide}));
                        }
                        if (!shouldHide || !video) {
                            restoreAdSettings();
                            lastSkip = null;
                            return;
                        }
                        if (accelerated?.video !== video) restoreAdSettings();
                        if (!accelerated) accelerated = {video, muted: video.muted, rate: video.playbackRate};
                        video.muted = true;
                        if (!video.paused && Number.isFinite(video.duration) && video.duration > 0 &&
                            video.playbackRate !== 8) {
                            video.playbackRate = 8;
                            media('ad-accelerated', video);
                        }
                        const selectors = '.ytp-skip-ad-button, .ytp-ad-skip-button, .ytp-ad-skip-button-modern, .ytp-ad-skip-button-container button';
                        for (const candidate of current.querySelectorAll(selectors)) {
                            const skip = candidate.closest('button,[role="button"]') || candidate;
                            if (skip.matches(':disabled,[aria-disabled="true"]')) continue;
                            const r = skip.getBoundingClientRect();
                            const x = (r.left + r.right) / 2, y = (r.top + r.bottom) / 2;
                            const hit = document.elementFromPoint(x, y);
                            if (!hit || !skip.contains(hit)) continue;
                            const now = performance.now();
                            if ((lastSkip === skip && now - lastSkipAt < 750) || now - lastSkipAt < 250) return;
                            lastSkip = skip;
                            lastSkipAt = now;
                            globalThis.__skytvReport(JSON.stringify({skipAd: {x,y}}));
                            return;
                        }

                    };
                    globalThis.__skytvSetAdFilter = enabled => {
                        adFilter = enabled;
                        sponsoredStyle.disabled = !enabled;
                        watchPlayer();
                    };
                    let observedPlayer;
                    const adObserver = new MutationObserver(updateAd);
                    const watchPlayer = () => {
                        const current = adFilter ? player() : null;
                        if (current !== observedPlayer) {
                            adObserver.disconnect();
                            observedPlayer = current;
                            if (current) adObserver.observe(current, {
                                subtree: true, childList: true, attributes: true,
                                attributeFilter: ['class','disabled','aria-disabled','hidden','style']
                            });
                        }
                        updateAd();
                    };
                    setInterval(watchPlayer, 100);
                    globalThis.__skytvReport(JSON.stringify({adFilterReady:true}));
                    document.addEventListener('loadstart', restoreAdSettings, true);
                    document.addEventListener('yt-navigate-start', () => {
                        restoreAdSettings();
                        hidingAd = false;
                        globalThis.__skytvReport(JSON.stringify({hideAd:false}));
                    });
                    let lastSample = 0;
                    document.addEventListener('timeupdate', e => {
                        if (!(e.target instanceof HTMLVideoElement) || performance.now() - lastSample < 5000) return;
                        lastSample = performance.now();
                        media('progress', e.target);
                    }, true);
                    setInterval(() => {
                        const video = player()?.querySelector('video');
                        if (video) media(video.ended ? 'heartbeat-ended' : video.paused ? 'heartbeat-paused' : 'heartbeat-playing', video);
                    }, 10000);
                    for (const kind of ['playing','waiting','stalled','pause','ended','error','emptied','abort','loadstart','loadedmetadata','seeking','seeked','suspend']) {
                        document.addEventListener(kind, e => {
                            if (e.target instanceof HTMLVideoElement) media(kind,e.target);
                        }, true);
                    }
                }
        )JS" R"JS(
                if (window === window.top) {
                    const consentHost = location.hostname === 'consent.youtube.com';
                    const reject = /^(reject all|recusar tudo|rechazar todo|tout refuser|alle ablehnen|rifiuta tutto)$/i;
                    const dismiss = /^(no thanks|not now|maybe later|dismiss|close|n\u00e3o,? obrigado[ao]?|agora n\u00e3o|dispensar|fechar)$/i;
                    const textOf = el => (el.textContent || '').replace(/\s+/g, ' ').trim();
                    const labelOf = el => (el.getAttribute('aria-label') || '').trim();
                    const buttonSelector = 'button, [role="button"], input[type="submit"]';
                    const clicked = new WeakMap();
                    const click = (el, names) => {
                        if (el.disabled || el.getAttribute('aria-disabled') === 'true' ||
                            !el.getClientRects().length ||
                            ![labelOf(el), textOf(el), el.value || ''].some(label => names.test(label))) return false;
                        const now = performance.now();
                        if (now - (clicked.get(el) ?? -10000) < 2500) return false;
                        clicked.set(el, now);
                        el.click();
                        return true;
                    };
                    const clickMatching = (root, names) => {
                        for (const el of root.querySelectorAll(buttonSelector)) {
                            if (click(el, names)) return;
                        }
                    };
                    const promotion = /where(?:['’]?s)?\s+(?:(?:the|your)\s+)?music\s+meets?\s+(?:your\s+)?desktop|music\s+meets?\s+your\s+desktop|youtube music web player|take your music to the next level|youtube premium|\bdid\s+(?:you|u)\s+know\b/i;
                    const cleanPrompts = () => {
                        if (consentHost) clickMatching(document, reject);
                        for (const dialog of document.querySelectorAll(
                            'ytd-consent-bump-v2-lightbox, ytd-consent-bump-lightbox'))
                            clickMatching(dialog, reject);
                        // An inline offer may have no dialog role or stable component name.
                        for (const el of document.querySelectorAll(buttonSelector)) {
                            if (![labelOf(el), textOf(el)].some(label => dismiss.test(label))) continue;
                            let card = el.parentElement;
                            for (let level = 0; card && level < 12; ++level, card = card.parentElement) {
                                if (card === document.body || card.matches('ytd-app, ytd-watch-flexy, ytd-page-manager')) break;
                                const content = textOf(card);
                                if (content.length > 850) break;
                                if (promotion.test(content)) {
                                    click(el, dismiss);
                                    break;
                                }
                            }
                        }
                    };
                    cleanPrompts();
                    setInterval(cleanPrompts, 500);
                }

                let lastEditing;
                const reportFocus = () => {
                    let active = document.activeElement;
                    while (active?.shadowRoot?.activeElement) active = active.shadowRoot.activeElement;
                    const editing = editable(active);
                    if (editing !== lastEditing) {
                        lastEditing = editing;
                        globalThis.__skytvReport(JSON.stringify({editing}));
                    }
                };
                globalThis.__skytvBlurEditing = () => {
                    let active = document.activeElement;
                    while (active?.shadowRoot?.activeElement) active = active.shadowRoot.activeElement;
                    if (editable(active)) active.blur();
                    reportFocus();
                };
                document.addEventListener('focusin', reportFocus, true);
                document.addEventListener('focusout', () => setTimeout(reportFocus, 0), true);
                setInterval(reportFocus, 200);
                document.addEventListener('click', e => {
                    setTimeout(reportFocus, 0);
                    const link = e.composedPath().find(node => node?.tagName === 'A');
                    if (link?.target?.toLowerCase() === '_blank') link.target = '_self';
                }, true);
                document.addEventListener('contextmenu', e => {
                    const link = e.composedPath().find(node => node?.tagName === 'A')?.href || '';
                    report(document.activeElement, link);
                }, true);
            })()
        )JS";

