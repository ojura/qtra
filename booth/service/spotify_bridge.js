(async () => {
  // A page that already has a bridge of this version keeps it, so a change to
  // this file reaches a page that is already bridged when bridgeVersion
  // changes or when the page loads again.
  const bridgeVersion = 20;
  if (window.__laricsDJ?.version === bridgeVersion) return {ready: true};
  if (!/spotify\.com$/.test(location.hostname) && !location.hostname.includes('xpui')) {
    return {ready: false, error: 'Waiting for the Spotify client.'};
  }

  // Spotify provides its services through a React context registry. The
  // bridge finds the provider in the running page's React fiber tree, because
  // module numbers differ between Spotify versions.
  let platform;
  const element = [...document.querySelectorAll('div')].find(node =>
    Object.keys(node).some(key => key.startsWith('__reactFiber$')));
  if (element) {
    let root = element[Object.keys(element).find(key => key.startsWith('__reactFiber$'))];
    while (root?.return) root = root.return;
    root = root?.stateNode?.current || root;
    const stack = [root], visited = new Set();
    while (stack.length && visited.size < 30000) {
      const fiber = stack.pop();
      if (!fiber || visited.has(fiber)) continue;
      visited.add(fiber);
      const value = fiber.memoizedProps?.value;
      if (value && typeof value.getSession === 'function' && typeof value.getRegistry === 'function') {
        platform = value;
        break;
      }
      if (fiber.child) stack.push(fiber.child);
      if (fiber.sibling) stack.push(fiber.sibling);
    }
  }
  if (!platform) return {ready: false, error: 'Spotify is loading its player connection.'};
  const session = await platform.getSession();
  if (session.isAnonymous) return {ready: false, error: 'Sign into Spotify to connect the DJ.'};
  const registry = platform.getRegistry();
  const resolve = name => {
    const symbol = [...registry._map.keys()].find(key => String(key) === `Symbol(${name})`);
    return symbol ? registry.resolve(symbol) : null;
  };
  const player = resolve('PlayerAPI');
  if (!player?.getQueue || !player?.getState || !player?.addToQueue) {
    return {ready: false, error: 'Spotify has not exposed its queue controls yet.'};
  }
  const harmony = player._harmony;
  const connectDevices = resolve('ConnectDevicesAPI');
  // The desktop client's page is xpui.app.spotify.com, and only the web
  // player (such as open.spotify.com) is a browser controller.
  const browserController = /spotify\.com$/.test(location.hostname) && !location.hostname.includes('xpui');
  // The desktop client does not have a Harmony controller. Its PlayerAPI and
  // its queue send each command to the client's player core (the ContextPlayer
  // service behind player._contextPlayer). The core applies the command to the
  // active Connect device, this computer or a remote one, and PlayerAPI shows
  // that device's state. Spotify's own Pause, Next and Add to queue controls
  // in this page make the same calls, also while the page shows "Playing on"
  // another device. The core answers each command with {error, reasons}, and
  // error 0 means OK. The desktop path sends every queue and transport command
  // to the device given by desktopTarget.
  const desktopTransport = !browserController && !harmony;
  // control states how this page sends queue and transport commands and why;
  // status() publishes it, and every command takes its path from
  // desktopTransport and harmony as control does.
  const control = desktopTransport
    ? {writes: 'desktop', reason: "The desktop client's player core sends each command to the active Connect device, "
        + 'this computer or a remote one, and shows that device\'s state.'}
    : harmony
      ? {writes: 'harmony', reason: "The web player's Connect controller (Harmony) sends each command to the active device by its ID."}
      : {writes: null, reason: 'The web player does not have a Connect controller (Harmony), so it refuses queue and transport commands.'};

  const number = (...values) => values.find(value => typeof value === 'number' && Number.isFinite(value));
  const deviceInfo = device => device ? {id: device.id, name: device.name, type: device.type,
    isLocal: !!(device.isLocal ?? device.local)} : null;

  function ensureActualState() {
    // Harmony can show synthetic local state (_hasFakeState) after it
    // transfers playback to its local streamer. A command that only controls
    // playback must not act on that state, so it fails here.
    if (harmony?._hasFakeState) throw new Error('Spotify is showing synthetic local state; reconnect to the active player first.');
  }

  // desktopTarget returns the active Connect device as the desktop client's
  // core reports it. When every device in its list is inactive, the core
  // marks its own device active; it sets connectionStatus to 'connected' only
  // while a remote device is active, and lists a transfer in progress as
  // connectingDevice. A command sent during a transfer could reach either
  // device, so it is refused.
  async function desktopTarget() {
    const state = typeof connectDevices?.getConnectState === 'function' ? await connectDevices.getConnectState() : null;
    const active = state?.activeDevice;
    if (!active?.id || active.isActive === false || active.is_active === false) {
      throw new Error('The desktop Spotify client does not report an active playback device.');
    }
    if (state.connectingDevice) throw new Error('Spotify is moving playback to another device; observe it again after the transfer.');
    if (active.isDisabled === true) throw new Error('The active Spotify device is disabled.');
    if (!(active.isLocal ?? active.local) && state.connectionStatus !== 'connected') {
      throw new Error('The desktop Spotify client is not connected to the active remote device.');
    }
    return active;
  }

  async function activeTarget() {
    ensureActualState();
    if (typeof harmony?.getDevices !== 'function') throw new Error('Spotify has not exposed active-device transport.');
    const devices = await harmony.getDevices();
    const active = Array.isArray(devices) ? devices.filter(device => device.is_active === true && device.id) : [];
    if (active.length !== 1) throw new Error('Spotify must identify one active playback device before transport control.');
    if (active[0].is_controllable !== true || active[0].is_observable !== true) {
      throw new Error('The active Spotify device cannot be controlled and observed from this controller.');
    }
    return active[0];
  }

  // writeTarget is the device that receives this page's queue and transport
  // commands, and observedSource is the playback state that confirms them.
  const writeTarget = desktopTransport ? desktopTarget : activeTarget;
  const observedSource = desktopTransport ? 'player-api' : 'harmony';

  // internalQueue returns the player's internal queue in the web player's
  // form: {revision, current_track, next_items, previous_items}, with uid,
  // uri, provider and hidden_in_queue on each item. The desktop core keeps
  // {queueRevision, track, nextTracks, prevTracks}, each track inside
  // contextTrack, and its convertQueueState leaves out an item whose metadata
  // has hidden 'true' or that was removed by the age restriction filter. Its
  // items are converted, and each keeps the core's own object in `entry`, so
  // a queue command sends the core's objects back unchanged.
  function internalQueue() {
    const value = player._queue.getInternalQueue();
    if (!desktopTransport || !value) return value;
    const item = entry => entry ? {uid: entry.contextTrack?.uid, uri: entry.contextTrack?.uri, provider: entry.provider,
      hidden_in_queue: entry.contextTrack?.metadata?.hidden === 'true'
        || (Array.isArray(entry.removed) && entry.removed.includes('age_restriction_filtered')), entry} : entry;
    return {revision: value.queueRevision === undefined || value.queueRevision === null ? null : String(value.queueRevision),
      current_track: item(value.track),
      next_items: Array.isArray(value.nextTracks) ? value.nextTracks.map(item) : null,
      previous_items: Array.isArray(value.prevTracks) ? value.prevTracks.map(item) : null};
  }

  // The logging parameters that Spotify's own player calls attach to a core
  // command, and the check of the core's answer.
  const commandLogging = () => ({commandInitiatedTime: {value: BigInt(Date.now())}});
  function requireCoreOk(answer, what) {
    if (answer?.error !== 0) {
      const detail = typeof answer?.error === 'number' ? ` (code ${answer.error}${answer.reasons ? ', ' + answer.reasons : ''})` : '';
      throw new Error(`Spotify's player core did not accept ${what}${detail}; inspect the actual queue and player.`);
    }
  }

  function normalize(item) {
    if (!item) return null;
    const metadata = item.metadata || {};
    const artists = item.artists?.map(a => a.name || a.profile?.name).filter(Boolean).join(', ');
    let art = item.album?.images?.[0]?.url || item.images?.[0]?.url || metadata.image_url || '';
    if (art.startsWith('spotify:image:')) art = `https://i.scdn.co/image/${art.split(':').pop()}`;
    const uri = item.uri || `spotify:track:${item.id}`;
    return {id: item.id || uri.split(':').pop(), uri, uid: item.uid || null,
      title: item.name || metadata.title || 'Unknown track',
      artist: artists || metadata.artist_name || '',
      album: item.album?.name || metadata.album_title || '', artUrl: art,
      durationMs: item.duration_ms || item.duration?.milliseconds || Number(metadata.duration || 0),
      explicit: !!(item.explicit || item.isExplicit),
      source: item.provider === 'queue' ? 'queue' : 'context'};
  }

  function searchRows(query) {
    const matches = label => typeof label === 'string'
      && (label.endsWith(`“${query}”`) || label.endsWith(`"${query}"`));
    const list = document.querySelector('[data-testid="track-list"]');
    if (!matches(list?.getAttribute('aria-label'))) return null;
    const row = list.querySelector('[data-testid="tracklist-row"]');
    if (!row) return null;
    let fiber = row[Object.keys(row).find(key => key.startsWith('__reactFiber$'))];
    let tracks;
    for (let i = 0; fiber && i < 60; ++i, fiber = fiber.return) {
      const props = fiber.memoizedProps;
      if (fiber.key === query && matches(props?.ariaLabel) && Array.isArray(props?.tracks)) tracks = props.tracks;
      if (!tracks?.length) continue;
      // The component that lists all songs runs a query of its own, separate
      // from the top search results. Its committed result is accepted only
      // when it belongs to this exact query and holds the same items as the
      // rendered rows.
      let hook = fiber.memoizedState, matchingQuery = false;
      const results = [];
      for (let j = 0; hook && j < 40; ++j, hook = hook.next) {
        const value = hook.memoizedState, key = value?.options?.queryKey;
        if (Array.isArray(key) && key[0] === 'searchCategoryResults' && key[1] === query
            && key[2]?.category === 'tracks') matchingQuery = true;
        if (value?.isSuccess === true && value.isPlaceholderData === false && value.isLoading !== true
            && Number.isFinite(value.dataUpdatedAt) && value.dataUpdatedAt > 0
            && typeof value.data?.requestId === 'string' && value.data.requestId.length > 0
            && Array.isArray(value.data.items)) results.push(value.data);
      }
      if (!matchingQuery) continue;
      for (const result of results) {
        const items = result.items.filter(item => item?.uri);
        if (items.length === tracks.length && items.every((item, index) => item === tracks[index])) {
          return {tracks, requestId: result.requestId};
        }
      }
    }
    return null;
  }

  async function applyQueueOrder(orderedQueuedUids, expectedQueuedUids, expectedCurrentUid, expectedDeviceId, resultFields) {
    let dispatched = false;
    try {
      const validUid = value => typeof value === 'string' && value.length > 0;
      const same = (left, right) => JSON.stringify(left) === JSON.stringify(right);
      const uniqueUids = values => Array.isArray(values) && values.every(validUid)
        && new Set(values).size === values.length;
      if (!uniqueUids(expectedQueuedUids) || !uniqueUids(orderedQueuedUids)
          || orderedQueuedUids.length !== expectedQueuedUids.length
          || orderedQueuedUids.some(id => !expectedQueuedUids.includes(id))) {
        throw new Error('The desired queue order must be an exact permutation of unique explicit occurrence UIDs.');
      }
      // Copy the caller's arrays before the first await, so a pending
      // operation keeps the preconditions that were validated at entry.
      expectedQueuedUids = expectedQueuedUids.slice();
      orderedQueuedUids = orderedQueuedUids.slice();
      if (resultFields.action === 'reorderQueue') {
        if (!validUid(expectedCurrentUid) || !validUid(expectedDeviceId)) {
          throw new Error('Queue reorder requires the expected current occurrence UID and active device ID.');
        }
        resultFields = {...resultFields, orderedQueuedUids};
      }
      const queueApi = player._queue;
      const manager = queueApi?._queueManager;
      const desktop = desktopTransport;
      // The web player changes the queue through Harmony's queue manager with
      // the device's ID; the desktop client sends SetQueue to its core, which
      // applies it to the active device. Both commands contain the revision.
      if (typeof queueApi?.getInternalQueue !== 'function'
          || (desktop ? typeof player._contextPlayer?.setQueue !== 'function' || typeof player.getState !== 'function'
            : typeof manager?.setInternalPlayerQueue !== 'function' || typeof harmony?.getCurrentState !== 'function')) {
        throw new Error('Spotify does not have a revision-checked, targeted queue change connection.');
      }
      const identity = item => [item?.uid, item?.uri];
      const signature = items => items.map(item => [item.uid, item.uri, item.provider, item.type,
        !!item.hidden_in_queue, item.metadata?.is_queued]);
      const explicit = items => items.filter(item => item.provider === 'queue' && !item.hidden_in_queue);
      const internal = () => {
        const value = internalQueue();
        if (!value || value.revision === undefined || value.revision === null
            || !Array.isArray(value.next_items) || !Array.isArray(value.previous_items)
            || !validUid(value.current_track?.uid) || !value.current_track?.uri) {
          throw new Error('Spotify does not have a complete revision and current occurrence for a queue change.');
        }
        return value;
      };
      const target = deviceInfo(await writeTarget());
      if (expectedDeviceId !== undefined && target.id !== expectedDeviceId) {
        throw new Error('The active Spotify device differs from the expected reorder device.');
      }
      const before = await bridge.status();
      const initial = internal();
      const current = identity(initial.current_track);
      if (expectedCurrentUid !== undefined && current[0] !== expectedCurrentUid) {
        throw new Error('The current Spotify occurrence differs from the expected reorder occurrence.');
      }
      const revision = initial.revision;
      let next = initial.next_items.slice();
      const previous = initial.previous_items;
      const originalNext = signature(next);
      const originalPrevious = signature(previous);
      const checkStatus = status => {
        if (status.playbackState.source !== observedSource) throw new Error('The active Spotify device does not have a complete playback clock.');
        if (status.playbackState.device && status.playbackState.device.id !== target.id) {
          throw new Error('The observed Spotify device changed during the queue change.');
        }
        if (!same(identity(status.nowPlaying), current)) throw new Error('The current Spotify occurrence changed during the queue change.');
      };
      checkStatus(before);
      const observedUids = before.queue.filter(item => item.source === 'queue').map(item => item.uid);
      if (!same(observedUids, expectedQueuedUids)
          || !same(explicit(next).map(item => item.uid), expectedQueuedUids)) {
        throw new Error('The explicit Spotify queue changed; observe its current order before reordering it.');
      }
      // Only the explicitly queued occurrences have to be unique. The new
      // order replaces just those items in next_items, so repeated context
      // items and delimiters keep their places and are not rebuilt from
      // status.queue.
      const byUid = new Map();
      for (const id of expectedQueuedUids) {
        const matches = next.filter(item => item.provider === 'queue' && item.uid === id);
        if (matches.length !== 1 || matches[0].hidden_in_queue) {
          throw new Error('Every reordered occurrence must exist exactly once in the explicit queue.');
        }
        byUid.set(id, matches[0]);
      }
      let slot = 0;
      next = next.map(item => item.provider === 'queue' && !item.hidden_in_queue
        ? byUid.get(orderedQueuedUids[slot++]) : item);
      const desiredUids = explicit(next).map(item => item.uid);
      const desiredNext = signature(next);

      const playing = desktop ? player.getState()?.item : (await harmony.getCurrentState())?.track_window?.current_track;
      if (!same(identity(playing), current)) {
        throw new Error('The current Spotify occurrence changed before queue dispatch.');
      }
      if ((await writeTarget()).id !== target.id) throw new Error('The active Spotify device changed before queue dispatch.');
      ensureActualState();
      const checkUnchanged = () => {
        const latest = internal();
        if (latest.revision !== revision || !same(identity(latest.current_track), current)
            || !same(signature(latest.next_items), originalNext)
            || !same(signature(latest.previous_items), originalPrevious)) {
          throw new Error('The Spotify queue revision or current occurrence changed before queue dispatch.');
        }
      };
      checkUnchanged();
      if (desktop ? player.getState()?.restrictions?.disallowSetQueueReasons?.length
          : manager._currentPlayerState?.restrictions?.disallow_set_queue_reasons?.length) {
        throw new Error('The active Spotify device currently forbids queue changes.');
      }
      if (same(desiredUids, expectedQueuedUids)) {
        const status = await bridge.status();
        checkStatus(status);
        if ((await writeTarget()).id !== target.id) throw new Error('The active Spotify device changed before the queue no-op was confirmed.');
        ensureActualState();
        checkUnchanged();
        if (!same(status.queue.filter(item => item.source === 'queue').map(item => item.uid), expectedQueuedUids)) {
          throw new Error('The explicit Spotify queue changed before the queue no-op was confirmed.');
        }
        return {ok: true, ...resultFields, moved: false, device: target, status};
      }
      // Call the queue manager or the core behind the UI directly, because
      // the public reorder wrappers do not return its answer. The web player's
      // call keeps the server's revision check (ignoreRevision: false) and
      // sends the change to the active device by its ID. The desktop core's
      // SetQueue contains the revision, as Spotify's own reorder does, and the
      // core applies it to the active device.
      const coreCommand = desktop ? {nextTracks: next.map(item => item.entry), prevTracks: previous.map(item => item.entry),
        queueRevision: BigInt(revision), loggingParams: commandLogging()} : null;
      dispatched = true;
      if (desktop) {
        requireCoreOk(await player._contextPlayer.setQueue(coreCommand), 'the queue change');
      } else {
        const accepted = await manager.setInternalPlayerQueue({revision, next_items: next, previous_items: previous},
          target.id, {ignoreRevision: false});
        if (accepted === false) throw new Error('Spotify did not accept the queue change for the active device.');
      }
      const deadline = Date.now() + 8000;
      while (Date.now() < deadline) {
        if ((await writeTarget()).id !== target.id) throw new Error('The active Spotify device changed before the queue change was confirmed.');
        const status = await bridge.status();
        checkStatus(status);
        const observed = internal();
        if (!same(identity(observed.current_track), current) || !same(signature(observed.previous_items), originalPrevious)) {
          throw new Error('The current occurrence or playback history changed before the queue change was confirmed.');
        }
        const observedNext = signature(observed.next_items);
        const publicOrder = status.queue.filter(item => item.source === 'queue').map(item => item.uid);
        if (same(publicOrder, desiredUids) && same(observedNext, desiredNext)) {
          return {ok: true, ...resultFields, moved: true, device: target, status};
        }
        if ((!same(publicOrder, expectedQueuedUids) && !same(publicOrder, desiredUids))
            || (!same(observedNext, originalNext) && !same(observedNext, desiredNext))) {
          throw new Error('The Spotify queue changed concurrently before the queue change was confirmed.');
        }
        await new Promise(resolve => setTimeout(resolve, 250));
      }
      throw new Error('Spotify queue change was sent, but the observed queue did not confirm it.');
    } catch (error) {
      return {error: String(error?.message || error), dispatched};
    }
  }

  const operations = window.__laricsDJ?.operations || new Map();
  let searchJob = null;
  let legacySearchSequence = 0;
  // currentRoute returns the player's current route. The desktop app routes
  // inside one page whose address stays /index.html, so the route is its
  // router's location. In a browser tab the address follows the router, and
  // the address is read when the router does not report a location. The
  // router keeps the path decoded and the address keeps it encoded, so both
  // are decoded before they are compared, and a path that fails to decode
  // (one with a literal "%") is compared as it is.
  const currentRoute = () => {
    const routed = platform.getHistory?.()?.location?.pathname;
    return typeof routed === 'string' ? routed : location.pathname;
  };
  const decodedRoute = route => {
    try { return decodeURIComponent(route); } catch { return route; }
  };
  const sameSearchRoute = destination => decodedRoute(currentRoute()) === decodedRoute(destination);
  const bridge = {
    version: bridgeVersion,
    operations,
    async status() {
      if (browserController) ensureActualState();
      const state = await player.getState();
      const queue = await player.getQueue();
      if (!state || !queue) throw new Error('Spotify is connecting to the active player.');
      const raw = typeof harmony?.getCurrentState === 'function' && !harmony._hasFakeState
        ? await harmony.getCurrentState() : null;
      if (browserController) ensureActualState();
      const rawTrack = raw?.track_window?.current_track;
      let current = state.item || queue.current;
      if (rawTrack?.uri) {
        const matching = [state.item, queue.current].find(track => track?.uri === rawTrack.uri);
        current = {...(matching || rawTrack), uri: rawTrack.uri, uid: rawTrack.uid ?? matching?.uid};
      }
      const item = normalize(current);
      const useRaw = typeof raw?.paused === 'boolean' && number(raw.position) !== undefined
        && !!rawTrack?.uri && rawTrack.uri === item?.uri;
      const stateTrack = state.item || queue.current;
      const sameStateOccurrence = stateTrack?.uri === item?.uri
        && !(stateTrack?.uid && item?.uid && stateTrack.uid !== item.uid);
      if (!sameStateOccurrence && !useRaw) throw new Error('Spotify changed playback occurrences before a complete clock was available.');
      const normalizedClock = sameStateOccurrence ? state : {};
      const paused = useRaw ? raw.paused : !!state.isPaused;
      const buffering = useRaw ? !!raw.loading : !!state.isBuffering;
      const stamp = Date.now();
      const playing = !!item && !paused && !buffering;
      const duration = [useRaw ? raw.duration : null, normalizedClock.duration, item?.durationMs]
        .find(value => typeof value === 'number' && Number.isFinite(value) && value > 0) || 0;
      const positionAnchor = useRaw ? raw.position : number(state.positionAsOfTimestamp, state.position);
      const timestampAnchor = number(useRaw ? raw.timestamp : null, normalizedClock.timestamp);
      const held = useRaw ? raw.paused === true || raw.loading === true
        : state.isPaused === true || state.isBuffering === true;
      const validAnchor = !!item && positionAnchor !== undefined && positionAnchor >= 0
        && (held || (timestampAnchor !== undefined && timestampAnchor > 0 && timestampAnchor <= stamp + 1000));
      // Callers still receive the numeric fields when an anchor is missing,
      // with the position defaulting to 0 and the timestamp to now, and
      // clockValid tells them whether real anchors were read. A clock built
      // from these defaults is not valid: validAnchor requires a position
      // anchor, and a timestamp anchor too unless playback is held.
      const position = Math.max(0, number(positionAnchor, 0));
      const sourceTimestamp = number(timestampAnchor, stamp);
      const speed = number(useRaw ? raw.playback_speed : null, normalizedClock.speed, 1);
      const elapsed = playing && sourceTimestamp > 0 ? Math.max(0, stamp - sourceTimestamp) * Math.max(0, speed) : 0;
      const progress = Math.max(0, position + elapsed);
      // Harmony can advance its cached position and timestamp on each read,
      // so a playing clock counts as valid only until its progress reaches a
      // known duration. A held position stays valid.
      const clockValid = validAnchor && (!playing || duration <= 0 || progress < duration);
      const device = typeof connectDevices?.getActiveDevice === 'function' ? await connectDevices.getActiveDevice() : null;
      return {
        nowPlaying: item ? {...item, playing, paused, buffering, clockValid, durationMs: duration,
          progressMs: duration > 0 ? Math.min(duration, progress) : progress,
          observedAt: stamp} : null,
        queue: [...(queue.queued || []), ...(queue.nextUp || []).slice(0, 8)].map(normalize).filter(Boolean),
        explicitQueueComplete: true,
        playbackState: {source: useRaw ? 'harmony' : 'player-api', paused, buffering, clockValid,
          positionMs: position, sourceTimestamp, device: deviceInfo(device)},
        control: {...control},
        observedAt: stamp
      };
    },
    beginSearch(query, searchId, expiresAt = Date.now() + 16000) {
      if (typeof query !== 'string' || !query.trim() || query.length > 512
          || typeof searchId !== 'string' || !/^[A-Za-z0-9_-]{8,128}$/.test(searchId)) {
        throw new Error('Supply a catalogue query and a unique search ID.');
      }
      const stamp = Date.now();
      if (typeof expiresAt !== 'number' || !Number.isFinite(expiresAt) || expiresAt > stamp + 17000) {
        throw new Error('Supply a valid catalogue request deadline.');
      }
      if (expiresAt <= stamp) return {searchId, state: 'cancelled'};
      if (searchJob?.id === searchId) {
        if (searchJob.query !== query) throw new Error('This catalogue search ID belongs to another query.');
        return {searchId, state: 'pending'};
      }
      const destination = '/search/' + encodeURIComponent(query) + '/tracks';
      const sameQuery = sameSearchRoute(destination);
      searchJob = {id: searchId, query, destination, deadline: Math.min(expiresAt, stamp + 16000)};
      try {
        if (!sameQuery) platform.getHistory().push(destination);
      } catch (error) {
        searchJob = null;
        throw error;
      }
      // beginSearch records the search and changes the route when the page
      // shows another one, and then it returns; it does not start a wait, a
      // click or a playback call in the page. The client can observe the
      // player or send an explicit command before its next poll.
      return {searchId, state: 'pending'};
    },
    pollSearch(searchId) {
      const job = searchJob;
      if (!job || job.id !== searchId) return {searchId, state: 'cancelled'};
      if (!sameSearchRoute(job.destination)) {
        searchJob = null;
        return {searchId, state: 'cancelled'};
      }
      if (Date.now() >= job.deadline) {
        searchJob = null;
        return {searchId, state: 'error', error: 'Spotify search is still loading. Try again in a moment.'};
      }
      const rows = searchRows(job.query);
      if (rows) {
        searchJob = null;
        return {searchId, state: 'complete', tracks: rows.tracks.filter(t => t.isPlayable !== false).slice(0, 12).map(normalize)};
      }
      const text = document.querySelector('main')?.innerText || '';
      if (text.includes(job.query) && /No results found for|No results for/.test(text)) {
        searchJob = null;
        return {searchId, state: 'complete', tracks: []};
      }
      return {searchId, state: 'pending'};
    },
    cancelSearch(searchId) {
      const cancelled = searchJob?.id === searchId;
      if (cancelled) searchJob = null;
      return {searchId, state: 'cancelled', cancelled};
    },
    async search(query) {
      // bridge.track still calls this waiting search. SpotifyClient calls
      // beginSearch and pollSearch instead, so its shared transport lock is not
      // held while a search waits.
      const searchId = `legacy-${Date.now()}-${++legacySearchSequence}`;
      bridge.beginSearch(query, searchId);
      try {
        while (true) {
          const result = bridge.pollSearch(searchId);
          if (result.state === 'complete') return result.tracks;
          if (result.state === 'cancelled') throw new Error('This catalogue search was superseded.');
          if (result.state === 'error') throw new Error(result.error);
          await new Promise(resolve => setTimeout(resolve, 180));
        }
      } finally {
        bridge.cancelSearch(searchId);
      }
    },
    async trackInQueue(uri) {
      if (!/^spotify:track:[A-Za-z0-9]{22}$/.test(uri)) throw new Error('Invalid track.');
      const q = await player.getQueue();
      const known = [q.current, ...(q.queued || []), ...(q.nextUp || [])].find(t => t?.uri === uri);
      return known ? normalize(known) : null;
    },
    async track(uri) {
      const known = await bridge.trackInQueue(uri);
      if (known) return known;
      const results = await bridge.search(uri);
      const found = results.find(t => t.uri === uri);
      if (!found) throw new Error('Find this track in search again before requesting it.');
      return found;
    },
    async enqueue(uri, requestId) {
      if (!/^spotify:track:[A-Za-z0-9]{22}$/.test(uri)) throw new Error('Invalid track.');
      if (operations.has(requestId)) return operations.get(requestId);
      const pending = (async () => {
        const validUid = value => typeof value === 'string' && value.trim().length > 0;
        const identity = item => [item?.uid, item?.uri];
        const same = (left, right) => JSON.stringify(left) === JSON.stringify(right);
        const queueApi = player._queue, manager = queueApi?._queueManager;
        const desktop = desktopTransport;
        let before, target;
        try {
          ensureActualState();
          // The web player adds through Harmony's queue manager with the
          // device's ID; the desktop client sends AddToQueue to its core,
          // which adds to the active device's queue.
          if (typeof queueApi?.getInternalQueue !== 'function'
              || (desktop ? typeof player._contextPlayer?.addToQueue !== 'function' || typeof player.getState !== 'function'
                : typeof manager?.addToQueue !== 'function' || typeof harmony?.getCurrentState !== 'function'
                  || !manager._currentPlayerState)) {
            throw new Error('Spotify does not have an awaitable, targeted queue-addition connection.');
          }
          target = deviceInfo(await writeTarget());
          if (browserController && target.isLocal) throw new Error('Queue additions require the active standalone Spotify device.');
          before = await player.getQueue();
          if (!before || !Array.isArray(before.queued)) throw new Error('Spotify has not supplied its current explicit queue.');
          if (!validUid(before.current?.uid) || !before.current?.uri) throw new Error('Spotify has not identified the current occurrence for the queue addition.');
          const observed = await bridge.status();
          if (observed.playbackState.source !== observedSource || observed.playbackState.device?.id !== target.id
              || !same(identity(observed.nowPlaying), identity(before.current))) {
            throw new Error('The actual Spotify occurrence or device changed before the queue addition.');
          }
          if ((await writeTarget()).id !== target.id) throw new Error('The active Spotify device changed before queue-addition dispatch.');
          ensureActualState();
          const latest = internalQueue();
          const queued = latest?.next_items?.filter(item => item.provider === 'queue' && !item.hidden_in_queue);
          if (!same(identity(latest?.current_track), identity(before.current)) || !Array.isArray(queued)
              || !same(queued.map(identity), before.queued.map(identity))) {
            throw new Error('The Spotify current occurrence or explicit queue changed before queue-addition dispatch.');
          }
          if (desktop ? player.getState()?.restrictions?.disallowAddToQueueReasons?.length
              : manager._currentPlayerState?.restrictions?.disallow_add_to_queue_reasons?.length) {
            throw new Error('The active Spotify device currently forbids queue additions.');
          }
        } catch (error) {
          return {error: String(error?.message || error), dispatched: false};
        }
        const initialCurrentUid = before.current?.uid;
        const previousCount = before.queued.filter(t => t.uri === uri).length;
        const previousUids = new Set(before.queued.map(t => t.uid));
        previousUids.add(initialCurrentUid);
        try {
          // The public wrappers do not return the answer of the manager or the
          // core, and the web player's wrapper does not pass a device. Await
          // the manager's command, sent to the observed playback device, or
          // the core's AddToQueue, the message that Spotify's own Add to queue
          // sends for one track.
          if (desktop) {
            requireCoreOk(await player._contextPlayer.addToQueue({track: {uri}, loggingParams: commandLogging()}),
              'the queue addition');
          } else {
            const accepted = await manager.addToQueue([uri], target.id);
            if (accepted === false) throw new Error('Spotify did not acknowledge the queue addition; inspect its actual queue.');
          }
          const deadline = Date.now() + 6000;
          while (Date.now() < deadline) {
            ensureActualState();
            const after = await player.getQueue();
            if ((await writeTarget()).id !== target.id) throw new Error('The active Spotify device changed before the queue addition was confirmed.');
            ensureActualState();
            if (!after || !Array.isArray(after.queued)) throw new Error('Spotify returned an incomplete queue after the addition.');
            const matching = after.queued.filter(t => t.uri === uri);
            const added = matching.filter(t => validUid(t.uid) && !previousUids.has(t.uid));
            if (matching.length > previousCount && added.length === 1) {
              return {queued: true, uri, requestId, uid: added[0].uid};
            }
            const current = after.current;
            if (validUid(initialCurrentUid) && current?.uri === uri && validUid(current.uid)
                && current.uid !== initialCurrentUid && !previousUids.has(current.uid)) {
              return {queued: true, uri, requestId, uid: current.uid};
            }
            await new Promise(resolve => setTimeout(resolve, 180));
          }
          throw new Error('Spotify received the queue command, but a new requested occurrence was not confirmed.');
        } catch (error) {
          return {error: String(error?.message || error), dispatched: true};
        }
      })();
      operations.set(requestId, pending);
      if (operations.size > 500) operations.delete(operations.keys().next().value);
      const result = await pending;
      if (result?.dispatched === false) operations.delete(requestId);
      return result;
    },
    async moveQueue(uid, beforeUid, expectedQueuedUids) {
      if (typeof uid !== 'string' || !uid || typeof beforeUid !== 'string' || !beforeUid || uid === beforeUid
          || !Array.isArray(expectedQueuedUids) || expectedQueuedUids.length < 2
          || !expectedQueuedUids.includes(uid) || !expectedQueuedUids.includes(beforeUid)) {
        return {error: 'Choose two distinct explicit queue occurrence UIDs for the move.', dispatched: false};
      }
      const ordered = expectedQueuedUids.filter(id => id !== uid);
      ordered.splice(ordered.indexOf(beforeUid), 0, uid);
      return applyQueueOrder(ordered, expectedQueuedUids, undefined, undefined, {action: 'moveQueue', uid, beforeUid});
    },
    async reorderQueue(orderedQueuedUids, expectedQueuedUids, expectedCurrentUid, expectedDeviceId) {
      return applyQueueOrder(orderedQueuedUids, expectedQueuedUids, expectedCurrentUid, expectedDeviceId, {action: 'reorderQueue'});
    },
    async setPaused(paused, expectedCurrentUid, expectedDeviceId) {
      let dispatched = false;
      try {
        const validId = value => typeof value === 'string' && value.trim().length > 0;
        if (typeof paused !== 'boolean' || !validId(expectedCurrentUid) || !validId(expectedDeviceId)) {
          throw new Error('Playback requires an explicit paused boolean, current occurrence UID and active device ID.');
        }
        const action = paused ? 'pause' : 'resume';
        const desktop = desktopTransport;
        if (desktop ? typeof player[action] !== 'function' || typeof player.getState !== 'function'
            : typeof harmony?.[action] !== 'function' || typeof harmony?.getCurrentState !== 'function'
              || typeof player._queue?.getInternalQueue !== 'function') {
          throw new Error('Spotify does not have a targeted, occurrence-checked playback connection.');
        }
        const target = deviceInfo(await writeTarget());
        if (target.id !== expectedDeviceId) throw new Error('The active Spotify device differs from the expected playback device.');
        let uri;
        const source = observedSource;
        const checkStatus = (status, admission = false) => {
          const playback = status?.playbackState, current = status?.nowPlaying;
          if (playback?.source !== source || typeof playback.paused !== 'boolean'
              || typeof current?.paused !== 'boolean' || playback.paused !== current.paused) {
            throw new Error('The active Spotify device does not have an explicit actual pause state.');
          }
          if (playback.device?.id !== expectedDeviceId) throw new Error('The observed Spotify device changed during playback control.');
          if (current.uid !== expectedCurrentUid || !current.uri || (uri && current.uri !== uri)) {
            throw new Error('The current Spotify occurrence changed during playback control.');
          }
          uri = current.uri;
          if (admission && (playback.buffering || current.buffering
              || playback.clockValid !== true || current.clockValid !== true)) {
            throw new Error('The actual Spotify playback state is buffering or does not have a valid clock; observe it again before controlling it.');
          }
          return playback;
        };
        const checkCurrent = () => {
          // This last check runs synchronously, so it catches a track change
          // that happened while the last read of the active device was waiting
          // for its result.
          const current = desktop ? player.getState()?.item : player._queue.getInternalQueue()?.current_track;
          if (current?.uid !== expectedCurrentUid || current.uri !== uri) {
            throw new Error('The current Spotify occurrence changed before playback control could be confirmed.');
          }
        };
        checkStatus(await bridge.status(), true);
        // Read the status again even when the pause state already matches, so
        // the result contains the latest clock and pause state. checkStatus
        // still requires the caller's exact occurrence and device.
        const latest = await bridge.status();
        const playback = checkStatus(latest, true);
        if ((await writeTarget()).id !== expectedDeviceId) throw new Error('The active Spotify device changed before playback dispatch.');
        ensureActualState();
        checkCurrent();
        if (playback.paused === paused) {
          return {ok: true, action: 'setPaused', paused, changed: false, device: target, status: latest};
        }
        if (desktop) {
          const restrictions = player.getState()?.restrictions;
          if (paused ? restrictions?.canPause === false : restrictions?.canResume === false) {
            throw new Error(`The desktop Spotify player currently disallows ${action}.`);
          }
        }
        dispatched = true;
        // The desktop PlayerAPI emits its cancellable UI event and then sends
        // the command to its core, which applies it to the active device, so
        // only the state read in the loop below confirms the change.
        const accepted = desktop ? await player[action]() : await harmony[action](target.id, {forceRemoteAction: true});
        if (accepted === false) throw new Error(`Spotify did not accept ${action} for the active device.`);
        const deadline = Date.now() + 8000;
        while (Date.now() < deadline) {
          const status = await bridge.status();
          const observed = checkStatus(status);
          if ((await writeTarget()).id !== expectedDeviceId) throw new Error('The active Spotify device changed before playback could be confirmed.');
          ensureActualState();
          checkCurrent();
          if (observed.paused === paused && !observed.buffering && !status.nowPlaying.buffering
              && observed.clockValid === true && status.nowPlaying.clockValid === true) {
            return {ok: true, action: 'setPaused', paused, changed: true, device: target, status};
          }
          await new Promise(resolve => setTimeout(resolve, 250));
        }
        throw new Error(`Spotify ${action} was sent, but the actual player's state did not confirm it.`);
      } catch (error) {
        return {error: String(error?.message || error), dispatched};
      }
    },
    async skip(direction, expectedCurrentUid, expectedDeviceId) {
      let dispatched = false;
      try {
        const validId = value => typeof value === 'string' && value.trim().length > 0;
        if (!['next', 'previous'].includes(direction) || !validId(expectedCurrentUid) || !validId(expectedDeviceId)) {
          throw new Error('Skip requires next or previous, the current occurrence UID and the active device ID.');
        }
        const desktop = desktopTransport;
        const method = desktop ? (direction === 'next' ? 'skipToNext' : 'skipToPrevious')
          : direction === 'next' ? 'nextTrack' : 'smartPreviousTrack';
        if (desktop ? typeof player[method] !== 'function' || typeof player.getState !== 'function'
            : typeof harmony?.[method] !== 'function' || typeof harmony?.getCurrentState !== 'function'
              || typeof player._queue?.getInternalQueue !== 'function') {
          throw new Error('Spotify does not have a targeted, occurrence-checked skip connection.');
        }
        const liveCurrent = () => desktop ? player.getState()?.item : player._queue.getInternalQueue()?.current_track;
        const target = deviceInfo(await writeTarget());
        if (target.id !== expectedDeviceId) throw new Error('The active Spotify device differs from the expected skip device.');
        let uri;
        const source = observedSource;
        const checkStatus = (status, admission = false) => {
          const current = status?.nowPlaying, playback = status?.playbackState;
          if (playback?.source !== source || typeof playback.paused !== 'boolean'
              || typeof current?.paused !== 'boolean' || playback.paused !== current.paused
              || !validId(current.uid) || !validId(current.uri)) {
            throw new Error('The active Spotify device does not have a complete actual playback state.');
          }
          if (playback.device?.id !== expectedDeviceId) throw new Error('The observed Spotify device changed during skip.');
          if (admission && (current.uid !== expectedCurrentUid || (uri && current.uri !== uri))) {
            throw new Error('The current Spotify occurrence changed before skip.');
          }
          if (current.uid === expectedCurrentUid && uri && current.uri !== uri) {
            throw new Error('Spotify reused the current occurrence with another recording during skip.');
          }
          if (admission && (current.buffering || playback.buffering || current.clockValid !== true
              || playback.clockValid !== true)) {
            throw new Error('Spotify is buffering or does not have a valid actual clock; observe it again before skipping.');
          }
          if (!Number.isFinite(status.observedAt) || status.observedAt > Date.now() + 1000
              || status.observedAt < Date.now() - 10000 || !Number.isFinite(current.progressMs) || current.progressMs < 0) {
            throw new Error('Spotify does not have a fresh position observation for skip.');
          }
          return current;
        };
        const first = await bridge.status();
        const opening = checkStatus(first, true);
        uri = opening.uri;
        if (desktop) {
          // Check the desktop player's own restrictions with the rule used for
          // Harmony's: a skip to the previous song needs either seeking, to
          // restart a song that has played for 3 s or more, or skipping back.
          const state = player.getState();
          const restrictions = state?.restrictions || {};
          if (state?.item?.uid !== expectedCurrentUid || state.item.uri !== uri) {
            throw new Error('The current Spotify occurrence changed before the skip restriction check.');
          }
          if (direction === 'next' ? restrictions.canSkipNext === false
              : (restrictions.canSeek === false || opening.progressMs < 3000) && restrictions.canSkipPrevious === false) {
            throw new Error('Spotify currently disallows the requested skip.');
          }
        } else {
          const raw = await harmony.getCurrentState();
          if (raw?.track_window?.current_track?.uid !== expectedCurrentUid
              || raw.track_window.current_track.uri !== uri || !Number.isFinite(raw.position) || raw.position < 0) {
            throw new Error('The current Spotify occurrence changed before the skip restriction check.');
          }
          const disallows = raw.disallows || {};
          if (direction === 'next' ? disallows.skipping_next
              : (disallows.seeking || raw.position < 3000) && disallows.skipping_prev) {
            throw new Error('Spotify currently disallows the requested skip.');
          }
        }
        const latest = await bridge.status();
        const initial = checkStatus(latest, true);
        if ((await writeTarget()).id !== expectedDeviceId) throw new Error('The active Spotify device changed before skip dispatch.');
        ensureActualState();
        const current = liveCurrent();
        if (current?.uid !== expectedCurrentUid || current.uri !== uri) {
          throw new Error('The current Spotify occurrence changed before skip dispatch.');
        }
        const before = {currentUid: expectedCurrentUid, uri, deviceId: expectedDeviceId,
          positionMs: initial.progressMs, observedAt: latest.observedAt, clockValid: true, buffering: false};
        const dispatchedAt = Date.now();
        dispatched = true;
        // Spotify's own behavior for a skip back applies: smartPreviousTrack
        // (and skipToPrevious in the desktop client) either goes to the
        // previous item or seeks the current one to zero, depending on the
        // player's own threshold.
        const accepted = desktop ? await player[method]() : await harmony[method](target.id, {forceRemoteAction: true});
        if (accepted === false) throw new Error(`Spotify did not accept ${direction} for the active device.`);
        const deadline = Date.now() + 8000;
        while (Date.now() < deadline) {
          const status = await bridge.status();
          const observed = checkStatus(status);
          if ((await writeTarget()).id !== expectedDeviceId) throw new Error('The active Spotify device changed before skip could be confirmed.');
          ensureActualState();
          const live = liveCurrent();
          if (live?.uid !== observed.uid || live.uri !== observed.uri) {
            throw new Error('The current Spotify occurrence changed during skip confirmation.');
          }
          if (!observed.buffering && !status.playbackState.buffering && observed.clockValid === true
              && status.playbackState.clockValid === true && status.observedAt >= dispatchedAt) {
            let outcome;
            if (observed.uid !== expectedCurrentUid) outcome = direction;
            else if (direction === 'previous' && observed.uri === uri
                && before.positionMs - observed.progressMs >= 1000
                && observed.progressMs <= Math.max(0, status.observedAt - dispatchedAt) + 1000) {
              outcome = 'restarted';
            }
            // transport identifies the state that confirmed the outcome:
            // Harmony's, or the active device's state as the desktop client's
            // PlayerAPI shows it.
            if (outcome) return {ok: true, action: 'skip', direction, changed: true, outcome,
              fromUid: expectedCurrentUid, toUid: observed.uid, device: target, before, dispatchedAt, status,
              transport: desktop ? 'desktop' : 'harmony'};
          }
          await new Promise(resolve => setTimeout(resolve, 250));
        }
        throw new Error(`Spotify ${direction} was sent, but the bridge did not confirm an occurrence change or a restart.`);
      } catch (error) {
        return {error: String(error?.message || error), dispatched};
      }
    },
    // control() is the low-level transport behind /api/admin/pause, /resume
    // and /next. It does not take an expected occurrence or device. The
    // Harmony path targets the active device, the desktop path calls PlayerAPI
    // without desktopTarget, and next calls skipToNext() without a target or a
    // confirmation in every mode. setPaused and skip are the checked commands
    // (booth/docs/spotify-transport.md).
    async control(action) {
      if (action === 'next') {
        await player.skipToNext();
        return {ok: true, action};
      }
      if (action !== 'pause' && action !== 'resume') throw new Error('Unknown playback action.');
      let target = null;
      if (typeof harmony?.[action] === 'function' && typeof harmony?.getCurrentState === 'function') {
        target = deviceInfo(await activeTarget());
        const before = await bridge.status();
        if (before.playbackState.source !== 'harmony') throw new Error('The active Spotify device does not have a complete playback clock.');
        if (before.playbackState.device && before.playbackState.device.id !== target.id) {
          throw new Error('The observed Spotify device changed before transport dispatch.');
        }
        if ((await activeTarget()).id !== target.id) throw new Error('The active Spotify device changed before transport dispatch.');
        ensureActualState();
        // The page-level wrappers emit UI actions that can be cancelled, so
        // the command goes through the Connect controller (Harmony) to the
        // device selected by activeTarget.
        const accepted = await harmony[action](target.id, {forceRemoteAction: true});
        if (accepted === false) throw new Error(`Spotify did not accept ${action} for the active device.`);
      } else {
        if (browserController) throw new Error('The Spotify web controller does not have a targeted transport connection.');
        await player[action]();
      }
      const deadline = Date.now() + 8000;
      while (Date.now() < deadline) {
        if (target && (await activeTarget()).id !== target.id) {
          throw new Error('The active Spotify device changed before transport could be confirmed.');
        }
        const status = await bridge.status();
        const observed = status.playbackState;
        if (target && observed.device && observed.device.id !== target.id) {
          throw new Error('The observed Spotify device no longer matches the transport target.');
        }
        if ((!target || observed.source === 'harmony') && observed.paused === (action === 'pause') && !observed.buffering) {
          return {ok: true, action, device: deviceInfo(target), status};
        }
        await new Promise(resolve => setTimeout(resolve, 250));
      }
      throw new Error(`Spotify ${action} was sent, but the active player's state did not confirm it.`);
    }
  };
  window.__laricsDJ = bridge;
  return {ready: true};
})()
