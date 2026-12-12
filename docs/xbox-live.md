# Xbox Live

Status: the game's own Xbox Live pages run on the PC port against the
project's matchmaker, and Live fights run on the rollback netcode. Two
scripted runners on one machine have logged on, found each other with Quick
Match, met in the game's lobby and played three Team Battle matches without
a desync. The matchmaker pairs lobby members with each other, which the
game's own spectating needs: a spectator subscribes to one fighter's state
stream, and a match whose two fighters both joined a host who is not
fighting needs the same path. Friends, invites, rankings, voice chat, text chat
and two machines across the internet have only run in unit tests.

## Turning it on

Live is on unless the runner starts with `RECOMP_LIVE=0`. Off, the Live pages
report no account, as before. A Loopback test session (`RECOMP_ROLLBACK=loopback`)
or a synctest (`RECOMP_SYNCTEST`) keeps Live off.

- **Matchmaker.** Live uses the built-in matchmaker.
  `RECOMP_LIVE_SERVER=host:port` (or just `host`) overrides it.
- **Identity.** The first start writes a random 32-byte secret to
  `.recomp-storage/live-identity.bin`. The account's Ed25519 key pair and
  XUID, and the older HMAC account's XUID, proof and key, all come from it
  ([Accounts](matchmaking.md#accounts)), so copying
  the file moves the account and losing it loses the account. Anyone who
  reads the file can log on as the account. `RECOMP_LIVE_IDENTITY=<file>` uses
  another file, which is how two runners on one machine get two accounts.
  Keep the identity file, and any `RECOMP_LIVE_IDENTITY` file, out of shared or synced
  folders and bug reports. The runner creates a new one readable by the
  player alone (0600) on Linux and macOS; on Windows the file takes its
  folder's permissions. It never changes the permissions of a file that is
  already there.
- **Known servers.** After the first Ed25519 logon on a matchmaker, the
  runner adds its `host:port` and the key it signs with as a line to
  `live-identity.bin.servers.txt` beside the identity file (the identity
  file's name and `.servers.txt`), and refuses that server's answers under
  any other key; stderr names the line to remove if its operator replaced
  the key. A matchmaker that predates the Ed25519 logon gets the HMAC logon,
  and its line is `host:port` alone: the runner never sends that server the
  proof again. Keep the list with the identity file
  when you move the account. If such a matchmaker lost its accounts, the logon
  fails and stderr names the line to remove from that file to register
  again; that registration sends the proof once more. A list that is there
  but cannot be read counts as naming every server, so a matchmaker that
  says "no account" is refused the same way until the file can be read.
- **What the server sees.** Nothing goes out until the game's first Live
  request. A logon sends the player's IP address and port, XUID, build
  digest and profile name (the gamertag). Any player who joins a host, or
  CONNECTs to it, gets the host's IP address and port, as on the Xbox.
- **Voice chat.** PC SETTINGS' **Voice Chat** row (Audio) picks **Muted**
  (the default), **On** or **Off**, and `voiceChat` in `launcher.json` keeps
  it. Muted turns native Xbox Live voice chat on with the microphone muted:
  you hear the other players and the voice settings pages work, but nothing
  is captured or sent until you press **F7**. The recording device stays
  closed while muted, so Bluetooth headsets such as AirPods keep their
  full-quality stereo output. On starts the microphone
  unmuted. Off turns voice chat off: no communicator and no microphone.
  `RECOMP_VOICE=0` forces Off and `RECOMP_VOICE=1` forces On.
  Online Settings' **VOICE OUTPUT** row adds **OFF** after **XBOX
  COMMUNICATOR** and **SPEAKER**. The profile (`ups.dat`) keeps it. OFF
  turns all voice off for that profile but keeps the communicator, so the
  Online Settings page stays usable: the microphone closes, nothing is sent
  and no other player is heard. Either OFF or Voice Chat Off silences all
  voice, including voice mail, and both changes apply at once. While the
  microphone is muted or VOICE OUTPUT is OFF, your lobby row shows the
  game's muted icon (`lobby_voice_icon`, `0x2a8760`) instead of the
  headset. Other players still see the headset.
  `input_adapter.c` reports a virtual Xbox Communicator
  on port 0 (`XPeekDevices` / `XGetDevices` / `XGetDeviceChanges`),
  `xvoice_adapter.c` and `voice_capture_sdl.cpp` capture 16 kHz mono PCM from
  the host microphone through SDL3 (or silence if no microphone is present),
  and `dsound_stream_adapter.c` plays `DirectSoundCreateStream` 8 kHz mono PCM
  into dedicated `audio_output` slots (`260..271`; XVoice headphone XMOs use
  `272..275`). The game's own XHV codec
  and voice mask DSP run natively in guest code. Press **F7** to mute or
  unmute the microphone. During rollback fights, voice datagrams (msg type 7)
  arrive on live frames and stay off the rewind log, and voice completion
  pumps skip hidden rollback reruns.
- **Opus voice.** Between two runners of this build, voice is 48 kHz Opus
  instead of the game's 8 kHz XHV codec (`live_voice.c`). The game still
  decides who talks and who hears: the runner reads its talker tables, mute
  list and voice privilege, and never writes guest memory. A second SDL3
  stream captures the microphone at 48 kHz, the game's Voice Mask (preset
  or CUSTOM, from `0xf24b44`) is applied by a host vocoder
  (`voice_mask_dsp.c`), and libopus encodes 20 ms frames (VOIP, 24 kb/s,
  DTX, in-band FEC; silent frames are not sent). The frames travel as `D2GD`
  kind 4 on the peer's route or the matchmaker's relay. Each runner offers
  Opus with a bodiless HELLO every 2 s until the peer answers in kind; from
  then on the game's type 7 voice to and from that peer is dropped, so a
  runner without Opus (or one started with `RECOMP_VOICE_CODEC=xhv`) keeps
  the game's own voice. Received frames pass a 40-60 ms jitter buffer, lost
  frames are concealed for up to 60 ms, and each talker plays on a host
  voice slot (`276..283`); the talk icons follow the decoded voice. On the
  voice settings pages the runner plays its own encoded and masked voice
  back instead of the game's loopback. `RECOMP_VOICE_MIC` picks the
  microphone by name (exact, else a substring, ignoring case; the default
  device otherwise) and `RECOMP_VOICE_VOLUME` sets the voice playback
  volume in percent (0 to 200, default 100). Voice Chat Off (or
  `RECOMP_VOICE=0`) and VOICE OUTPUT OFF turn all voice off: the runner
  still offers Opus, but it captures, sends and plays nothing and drops the
  frames that arrive.
- **Session text chat.** Press **T** in a Live session (lobby, fight or
  spectating) to type a Twitch-style chat message (`Enter` sends, `Esc`
  cancels), and **F8** to hide or show the chat overlay (`live_chat.c` /
  `overlay_imgui_panel.cpp`). Chat lives in host memory only so it cannot
  desync rollback, and both the matchmaker and client apply a word-aware slur
  filter (`recomp_netplay_chat_banned` / `chat_banned`).

## Online and offline

The run switches itself at the player's logon. Booting starts offline: the
game's offline pages play with the player's mods, a free-running clock and
ordinary disc reads. The account page's `XOnlineLogon` (bound as
`live_logon`) switches to online mode at the next presented frame. Leaving
DOA ONLINE ends `online_logoff` (`0x2a4010`) with
`XOnlineTaskClose(g_online_logon_task)`, whose binding `live_task_close`
switches back and calls `backend->logoff()` (`live_xonline_cleanup` calls it
too); a failed logon the game then closes counts as leaving.

Online, what the rollback fights need is on: guest time is locked to the
frame, disc reads are synchronous and DirectSound buffers follow the same
frame clock. Since guest time then follows the frames, each online frame
outside a fight waits on the runner's 60 Hz grid as fight frames do, so the
Live pages, lobby and spectating cannot run faster than 60 frames a second. The free camera, random CPU costumes and the Dynamic KO replay
stay off, since they change one game's memory or timing. The fight HUD, the
hit voices and the netplay stats readout are not forced off: each player's PC
SETTINGS row decides, online too, because none of them writes guest memory the
desync check hashes, and the voices and the readout are host output only.
Leaving puts the rest back, honouring the player's settings.

A Loopback (`RECOMP_ROLLBACK=loopback`) or synctest run stays online for the
whole run.

## How it fits

The game links Microsoft's XOnline and XNet libraries statically. The port
replaces them at the API boundary, like the D3D8 and DirectSound adapters:

- `recomp-runtime/live_xapi.c` (with stat/leaderboard marshaling in
  `recomp-runtime/live_xapi_stats.c`) binds the guest's XOnline and XNet entry
  points (`recomp_live_lookup`, reached from `recomp_lookup_manual`). It
  writes the records the game reads (logon users, search results, friends,
  stats, QoS) and runs the game's asynchronous tasks. A stored stat the service
  has no value for is written back with type 0, which the game reads as no data
  (the score, -2, reads as an INT64 0 instead)
  ([matchmaking](matchmaking.md#friends-invites-mutes-and-rankings)).
- `recomp-runtime/live_backend.h` is the service those calls use. The
  matchmaker client (`live_client.c`) implements it for play;
  `live_backend_local.c` implements it in memory for tests.
- `recomp-runtime/live_client.c` speaks the matchmaker's Live packets,
  kinds 12 and up ([matchmaking](matchmaking.md#xbox-live)). CONNECT repeats
  with the same request id about once a second, for up to a minute, until a
  checked packet from the other player arrives. Each repeat has the
  matchmaker send both LPEERs again, so a lost packet on either side does not
  hang a join. A host learns the joiner from that LPEER and answers with one
  CONNECT of its own, as it does for a new pairing with a known player (a
  rematch after the old pairing lapsed); the matchmaker grants each side the
  other's stats only after both asked.
- `recomp-runtime/live_transport.c` owns one UDP socket for the matchmaker,
  the game's own datagrams and the rollback session. Each pairing's LPEER
  carries a random pair token, which both players' punches repeat, so a past
  partner cannot move a path or end a session. A punch is its own datagram
  kind and never reaches the game, whatever its token. Two players punch through to
  each other and fall back to the matchmaker's relay after 1.5 s (while
  continuing direct upgrade punches every 2 s for 30 s — reopened on mid-session
  relay fallback, repeated LPEER, `--relay-only` exit, or new rollback bind —
  and then every 15 s while traffic is active or rollback is bound unless
  `--relay-only` was forced, upgrading seamlessly to direct P2P if a checked
  punch arrives later). The relay carries
  the largest rollback packet (1,185 bytes); a larger game datagram on the
  relay fails with `WSAEMSGSIZE`. When the game has sent to a player and
  heard nothing checked back for 10 s, the transport asks the matchmaker for
  that player again, so a host whose game restarted elsewhere is found anew;
  a quiet player the game is not sending to is left alone. An introduction
  the game did not ask for never takes the slot of a player heard in the
  last 10 s. The same socket carries the QoS probes: `XNetQosLookup` starts
  a request per guest handle, and the transport sends five small `D2GD`
  probes on the peer's own route (direct or relay). The other runner answers
  them without passing them to its game, so the minimum and median round
  trip and the sent/received counts are measured on the path a fight would
  use. A peer that does not answer (an older runner, or one still opening
  its path) keeps the shipped 50 ms; a search result probes the listed host
  through the matchmaker (`SEARCH_QOS`) without revealing endpoints and falls
  back to 50 ms if the host does not answer. A peer
  forgotten mid-request is the console's no-reply entry. Probes are at most one per 100 ms and are not
  sent while a rollback session is bound.
- The guest's `recvfrom` passes only datagrams shaped as the game's own
  senders build them (`recomp_live_game_datagram_ok` in
  `recomp-runtime/live_game_datagram.c`): each type's exact
  length, at most 8 players in a list, names that end inside their fields,
  type 15's handler index below 12, and the lockstep start's frames and delay
  in the host's own ranges. The game's handlers trust these fields as Xbox
  Live's signed consoles were trusted, so any other datagram is dropped.
  The first drop of each type prints one `dropped a malformed` line. The
  game's own empty type-15 replies (not chosen yet, handlers 0-3; not ready,
  handler 5), which it resends every second, are dropped without one
  (`recomp_live_game_datagram_expected_drop`).

## Fights

`recomp-runtime/live_fight.c` hooks the game's Live fight. The game's
first-round start (`battle_online_round_start`) runs as on the Xbox,
including its ready handshake. The rollback session starts on the first
frame after it returns, in `RollbackMode::Live`
(`recomp-runtime/netplay_session.cpp`), and replaces the game's delay-based
lockstep for the rest of the match. The game's lockstep stop rides a pad
bit so both sides end the session on the same frame. The desync check
hashes fight state only, since the Live pages around the fight differ per
side. It also leaves out what each player's own widescreen and 5.1 choices
shape inside the fight block (the camera's framing, field of view and
matrices, which the 16:9 camera sets differently, and the music track), so
players with different settings can fight each other. A desync, a timeout, a
failed rewind or a save on a mispredicted frame ends the session without
stopping the runner, and the other runner is told so it ends its session too.
After a timeout, both games are told that a player left; when a runner quits,
the game left behind uses type 6 player left with the opponent's XUID. The host
— or, based on Ghidra analysis and synthetic tests (not yet live-verified in a
3+ player lobby), the slot-0 successor when the host itself dropped — handles
type 6 locally, which removes the player, broadcasts the updated type-10 roster
to the room, ends the fight, and either updates the matchmaker session (on the
host) or migrates hostship (on the successor). In a 3+ player lobby where two
non-host clients are fighting and one drops, the remaining client instead
attempts a best-effort network forward of type 6 to the live host so the host
removes the dropped player and broadcasts type 10 without the client hijacking
hostship; if no route to the host is reachable, the game's own silence timer
ends the fight. An opponent
already missing from the session table gets nothing, and the game's own silence
timer ends the fight. Type 17 is the game's join refusal, not a leave, so the
runner never sends it. After a desync, a failed rewind or a
mispredicted save on either side, both players stay connected and both games'
own lockstep carries the match on. A 0.6.0 or older runner does not understand
that message, so it waits out the timeout and leaves; when such a runner finds
the desync itself, it still sends the old goodbye, and the game is told that a
player left. A fight waits 15 s for a silent opponent before it ends.
Start opens the game's own online pause menu on the side whose player pressed
it. Its pause poll reads the active guest port (`g_frontend_active_pad`,
usually port 0), each console's own controller, and the opponent's pad sits on
the spare port (`1` when active is `0`, else `0`); the fight keeps running
behind the menu. Rumble drives only the local controller too, and detached
friend or invite mutations are suppressed during hidden rollback reruns so an
open Friends or Players overlay never duplicates backend requests. A profile
save cannot be taken back, so the fight
runs in lockstep (window 0) while a Live page that writes the profile is open
over it: ONLINE OPTIONS' voice settings and volume settings pages (the
friends and recent players pages write nothing, and keep the rollback window),
and while any profile or save file or folder (`UDATA`, `TDATA`) is open, as
when a rematch saves at match start. Backing out of voice settings saves on
the frame the page starts leaving, while
it is still open, so the write lands on a frame whose pads are confirmed. A
save the game writes mid-fight still waits for the other player's input; if
that input proves a frame before the save mispredicted, the session ends as
`rollback:save-mispredicted` and, like a failed rewind, hands the fight back
to the game's own Live code without stopping the runner (the other player gets
a non-leaving session-ended notice, whose 5th byte names the end so its log
shows why, e.g. `rollback:unrestorable`). Only a Loopback test run stops the
runner on it. See [rollback netcode](rollback-netcode.md) for how the
game's own lockstep works.

## Limits

- Voice chat has only run in unit tests so far; live two-machine audio and
  voice-mask sessions have not been tested yet, for the game's XHV voice and
  for Opus voice. The host Voice Mask is a semantic replacement for the XHV
  effect, not a bit-exact copy. Remote voicemail
  upload/download (`XOnline` attachment transfer) is not wired to the
  matchmaker (local voicemail record/playback and live voice masks use the
  voice stream path).
- Session text chat has only run in unit tests so far; live two-machine
  matchmaker chat sessions have not been tested yet.
- Lobby spectating ran on one machine only: three and then four runners
  against a local matchmaker, with the session-membership rule. With three,
  the third watched the other two's match with the live stage, both fighters
  and the round timer; with four, both spectators did, one streaming from each
  fighter. Two machines have not run. The built-in matchmaker must be
  redeployed for the rule to apply.
- QoS measures a paired peer's round trip and loss with the probes above, so
  the session bars and the lockstep delay follow the real path. The result's
  sent and received probe counts carry the loss, but the game reads only the
  median and the flags. An old runner that ignores probes keeps the shipped
  50 ms. A search result has no direct route yet, so `SEARCH_QOS` probes the
  listed host through the matchmaker without revealing endpoints (a relay-path
  measurement that may differ from direct latency; an unresponsive host keeps the shipped 50 ms). The
  game turns the median into a delay in frames, `(3 * ms + 199) / 100`, and
  runs it as that many one-frame batches, clamped to 2..7: 50 ms gives the
  shipped 3, 20 ms gives 2, and 167 ms or more gives 7, which carries a
  round trip to about 220 ms. Past that, frames stall
  on the other side's pad, and a stalled frame returns before it reads this
  side's pad, so presses are lost. In an Italy to Philippines set at 305 ms,
  character select lagged by about a second and dropped inputs. The game's
  ring holds 16 batches of 4 frames, and older runners accept 1..4 frames
  and 2..7 batches, so a host runner asked for more than 7 (from 201 ms)
  sends 2 to 4 frames a batch instead (`recomp_live_lockstep_shape` in
  `live_fight_rules.c`): 305 ms asks for 11 and gets 6 batches of 2 frames,
  12 frames of input delay.
  The game sets the shape when the Live menu moves into a match
  (`0x2ab5b0`, on the session host, from the peer's QoS) and on Tag and Team
  Battle swaps. It skips the first in a tournament (game type 2) whose
  bracket is seeded while the settings' match counter (`+0x2a`, which the
  host's next-match step `0x29e6e0` raises) is still 0, and keeps the last
  shape. The session's own lockstep stop at a fight's end
  (`recomp_live_stop_lockstep`) resets the game's lockstep, which also put the
  shape back to 3 one-frame batches, so a lockstep the game started before
  it set the shape again ran at 3 frames at any round trip. Whether the menu
  sets it again before a rematch's character select is not confirmed. It now
  keeps the last shape, as the game's own stop does. The game never sent
  more than one frame a batch. Its own lockstep code, run for two emulated
  peers over a delayed link, stalls 26% of the frames at 7 one-frame batches
  and 68% at 3 with a 305 ms round trip, and none at 6 batches of 2; every
  shape the rule gives ran in sync and without stalls on a steady link. The
  shape keeps the game's two frames of slack, so jitter of more than about a
  frame each way still stalls single frames, and a batch that does not
  arrive stalls both sides for 5 frames and a round trip at any shape. Two
  runners have not played it yet.
  Rollback replaces the fight's lockstep, and no probe is
  sent while it runs, so the measured delay only paces the menus around a
  fight.
- Stat writes for an opponent are not tied to a played match: the client
  CONNECTs back to anyone the matchmaker introduces, so whoever CONNECTs to a
  host may write that host's stats for six hours. Each player writes their own
  stats anyway, so the rankings trust the clients. A board ranks by the score
  stat the game writes on it (-2), and a player with no row on a board reads
  as no data; feedback counts each sender once per target and type in the
  matchmaker's store ([matchmaking](matchmaking.md#friends-invites-mutes-and-rankings)).

## Log

With Live on, the runner's log carries `recomp live:` lines that place a
stuck online page:

- `screen:` whenever the game mode, the frontend scene, the Live page on top
  of the page stack (named after its update function in `g_live_page_table`),
  the session's player count, the match role or the lockstep flags change
  (`netplay_session.cpp` reads the state via `game_state.c`).
- Each logon, session, search, friends, mutelist, feedback and stats task when
  it starts, finishes or fails, and when the game closes one unfinished; each
  friend or invite operation's result (`live_xapi.c`).
- Each peer the matchmaker introduces or moves, and each one forgotten. Every
  10 s, each peer's game datagrams by type, both ways, with its path and when
  it was last heard; once when a peer has gone quiet, except the opponent of a
  rollback fight, whose silence the session reports itself (`live_transport.c`).

They include virtual peer addresses and task names, but no gamertags;
connection errors may include the configured matchmaker hostname or IP address.

## Testing

The Live unit tests are the ctest entries `recomp-runtime-live-xapi`,
`-live-transport`, `-live-identity`, `-live-client`, `-live-fight`, `-live-tv`,
`-netplay-session` and `-game-state`, and
`tools/test_matchmaker.py`. The client test and the
Python test share the byte transcript in `tools/live_vectors.json`.

## DOA TV (slotless spectating)

`recomp-runtime/live_tv.c` adds MK8 TV-style live spectating for all public
lobbies (open or full, with no host opt-out; private/invite-only lobbies stay
hidden and unspectatable) without occupying any of the 8 `g_session_players`
slots until the viewer decides to join:

- **Entry points:** Select the native **DOA TV** icon on the DOA ONLINE main
  menu carousel (drawn by `recomp-runtime/live_tv_ui.c` alongside the 2x3
  match-box browser and compact watching HUD) or press `RB / Black` to open
  the DOA TV browser (sorted with active fights first, then waiting lobbies,
  showing player counts and viewers); `RB / Black` on OptiMatch / Quick Match
  search results spectates the highlighted lobby; Friends shows spectating
  friends without claiming a lobby slot and `RB / Black` tunes into the same
  lobby.
- **On-demand fan-out:** When a lobby has 0 spectators, fighters send 0 extra
  bytes. When 1 to 16 spectators tune in, one active fighter uploads DOA2U's
  native `msg10` stream (12 pkt/s, ~45 kbps) via `TV_PUBLISH` to the
  matchmaker, which caches the latest match header and fans frames out via
  `TV_FRAME` with automatic failover to the second fighter. Spectators never
  learn any player's IP address until they join.
- **Shadow host:** While spectating, `live_tv.c` intercepts outgoing guest
  datagrams so zero packets reach the real host or fighters, and synthesizes
  DOA2U's native lobby (`type 2`/`10`/`14`), match-role (`type 8`) and `msg10`
  (`type 16`) datagrams locally (placing the spectator in slot >= 2 so
  `online_get_local_player_slot` returns `-1` even in 1-player or 8/8 lobbies).
  The spectator stays in `g_session_players`, as a retail joiner does; a
  viewer the host's last state still lists after backing out of the lobby
  is never seated as a fighter. The native lobby list (`0x8dc80`) shows only
  the real players: the slot-1 `Waiting` placeholder and the spectator
  itself are hidden while a shadow roster fills the table.
- **Controls & transitions:** A hideable native watching HUD bar (`Back`
  toggles UI) provides `A` Join Lobby (arming "Join after this match" mid-fight,
  or join/leave a first-come-first-served waitlist on full lobbies with a 10 s
  reserved slot hold and confirm prompt), `LB/RB` Prev/Next channel-surfing,
  and `B` back to the DOA TV match boxes. Non-host players in a real lobby
  can press `RB / Black` on the session lobby screen (between fights, with no
  overlay open) to step back to spectating; during fights and match setup
  `RB / Black` stays untouched for gameplay controls, and the lobby host stays
  in slot 0.

Two runners on one machine need a local matchmaker and two play folders,
each with its own saves:

    python tools/matchmaker.py --address 127.0.0.1 --port 47790 --store live-store.json

Start each runner with `RECOMP_LIVE_SERVER=127.0.0.1:47790` and its own
`RECOMP_LIVE_IDENTITY`; Live is on by default.
