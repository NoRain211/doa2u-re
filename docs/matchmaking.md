# Matchmaking

Players find each other through a small UDP server,
[tools/matchmaker.py](../tools/matchmaker.py). It is the Xbox Live service of
the game's own Live menus: accounts, session listings, friends, invites,
mutes, feedback and rankings, and it relays two paired players' packets when
punching fails ([Xbox Live](#xbox-live)).

## Why one UDP server

The server must see each player's public UDP address and, for the relay,
forward UDP. Cloudflare Workers cannot take inbound UDP, so a Worker could
not relay, and the game would also need STUN and TURN clients. One UDP
server does both jobs, and the runner's Live transport
(`recomp-runtime/live_transport.c`) talks to it over one UDP socket.

## Where it runs

Any host with a public IPv4 address and one open UDP port (47700 by default)
and Python 3.10 or later. It needs no other packages:

    python3 tools/matchmaker.py --port 47700

Without `--store` everything is in memory, and a restart forgets it.

`--relay-only` relays every Live pair and sends no endpoints, so no player
learns another's address.

`--store PATH` keeps the Live accounts and what belongs to them in one JSON
file (see [What Live stores](#what-live-stores)).

`--status` sets the seconds between status lines, 60 by default and 0 for
none. Each line counts the accounts, sessions, friends, requests, invites,
mutes, stats and feedback, the CONNECT pairs and the cached answers and their
KiB, then the relayed packets and KiB, the packets over a cap and the packets
whose cookie was refused since the line before (a new socket's first request
is one of them). It holds no addresses or names.

SIGTERM or Ctrl+C ends the server cleanly: it closes the socket and writes
what changed to the store before it exits, so `systemctl stop` or a restart
loses nothing.

`--log-level` sets per-event Live logging: `none`, `info` (default), or
`debug`. Every event identifies players only by gamertag and virtual
`10.x.x.x` address — public IP addresses, ports, cookies, nonces and proofs
are never logged. `info` logs account logons/logoffs (including timeouts and
NAT rebinds, without 5 s steady-state heartbeats), session create/update/end,
member list changes, peer introductions and refusals, first relay activation
per pair, invites, rejected mutations, and rate-limit cap hits. `debug` also
logs routine searches, finds, stat reads/writes, leaderboards, presence
changes, pair expiry, and refusals that a sender without a logon can cause
(LOGON with no live challenge or bad arguments, requests from an offline
socket) or that repeat per packet (pair cap).

The runner's built-in server is a deployed one; [Deploying](#deploying) says
how it is set up. The relay costs bandwidth: a Live session sends about 60
packets of about 100 bytes a second each way, which is about 45 MB an hour
for a relayed match. A relay in one place adds the detour to players far from
it.

## Deploying

The default server is an Oracle Cloud Always Free VM, named through
Cloudflare DNS, in the normal mode: punching first, relay when it fails.
These steps set up one like it.

1. Sign up with a US home region. Always Free compute is created only in
   the home region, so treat the choice as permanent; the region nearest
   the middle of the players keeps relayed matches even.
2. Set a small budget alert. Usage inside the Always Free limits stays
   free, and the alert catches anything that is not.
3. Create an instance from the Canonical Ubuntu 24.04 image on the
   VM.Standard.E2.1.Micro shape (1/8 OCPU, 1 GB, Always Free, two per
   account), with a public IPv4 address and SSH keys only. It is far more
   than the server needs and avoids the A1 capacity shortages. Ubuntu
   24.04 has Python 3.12; Oracle Linux 9's Python 3.9 is too old.
4. In the subnet's security list, add an ingress rule: source 0.0.0.0/0,
   UDP, destination port 47700 (and `::/0`, UDP 47700 if the instance has a
   public IPv6 address).
5. On the VM, from a copy of this repository's `tools` folder, once:

       sudo install -D -m 0644 -t /opt/doa2u-matchmaker matchmaker.py matchmaker_store.py matchmaker_tv.py ed25519.py
       sudo install -m 0644 matchmaker.service /etc/systemd/system/doa2u-matchmaker.service
       sudo iptables -I INPUT 1 -p udp --dport 47700 -j ACCEPT
       sudo ip6tables -I INPUT 1 -p udp --dport 47700 -j ACCEPT
       sudo apt-get update
       sudo DEBIAN_FRONTEND=noninteractive apt-get install -y iptables-persistent
       sudo netfilter-persistent save
       sudo systemctl daemon-reload
       sudo systemctl enable --now doa2u-matchmaker

   Oracle's Ubuntu images end the INPUT chain with a REJECT, so the port
   is opened there as well as in the security list. To update the server,
   reinstall `matchmaker.py`, `matchmaker_store.py`, `matchmaker_tv.py`,
   `ed25519.py` and `matchmaker.service` with the first two commands, then run
   `sudo systemctl daemon-reload` and `sudo systemctl restart doa2u-matchmaker`.
   The service keeps its store in `/var/lib/doa2u-matchmaker/live.json`
   (systemd makes the folder, readable by the service alone), so accounts,
   friends, stats and the server's Ed25519 key outlive a restart.
   `journalctl -u doa2u-matchmaker -f` shows a status line every minute.
6. From home, run the game with `RECOMP_LIVE_SERVER=<VM address>:47700`
   (or `[<VM IPv6 address>]:47700` for a literal IPv6 address)
   and log on. The next status line
   counts the account, and `online 1` while it stays logged on, which proves
   both firewalls let the port through.
7. In Cloudflare DNS, add an A record (and an AAAA record if the VM has a
   public IPv6 address) such as `mm` with the VM's public
   address and proxy status DNS only. Cloudflare's proxy carries HTTP, so a
   proxied name would not reach a UDP server.
8. Start the game with `RECOMP_LIVE_SERVER=<name from step 7>:47700` on two
   machines on different home networks; without it they would test the
   built-in server instead. Both should log on and see the other's
   session in the Live pages, which is also the first test of punching
   through real routers.

## Packets

Every packet starts with `D2MM`, version 2 and a kind. A request then carries
the socket's 8-byte nonce, the server's 8-byte cookie, a 4-byte request id and
the body. LIVE_RELAY has no request id: its body starts with the receiver's
virtual address. The server's packets carry the header and the nonce of the
client they go to, so an answer's body starts 14 bytes in; RELAY, COOKIE and
PUSH have no request id. Numbers are big endian. An endpoint is an IPv4
address and port in 6 bytes. Digests are the runner build's 64 hex
characters.

The runner's netplay digest starts from the compile-time base
`RECOMP_NETPLAY_BUILD`, which hashes the release's `NETPLAY` file (or a
checkout's Git object IDs for `recomp-runtime`, `xbe` and the pinned
`tools/xboxrecomp` revision) with the program manifest and executable;
startup then folds loaded mods into that base before sending it to Live.
Players see and join only sessions with their own digest. Once both builds
use `NETPLAY`, a release that changes only launchers, docs or packaging/update
tools (leaving the generated program manifest unchanged) still pairs with the
one before it (older `VERSION`-keyed releases cannot pair with a `NETPLAY`
release), while a runtime, executable reader, lifter, program-manifest or mod
change splits them ([development.md](development.md)).

| Kind | From | Body | Answer |
| --- | --- | --- | --- |
| 9 RELAY | server | a paired player's body, up to 1,200 bytes | — |
| 10 COOKIE | server | the cookie | the client stores it and sends its last request again with it |

Kinds 1 to 8 and 11 belonged to the Versus room protocol, which is gone;
their numbers stay unused.

UDP source addresses can be forged, so neither side takes one on trust. The
server answers a request without this minute's or the last minute's cookie
with COOKIE only and stores nothing. The cookie is the first 8 bytes of an
HMAC-SHA256 of the sender's endpoint and the minute, and the server takes
this minute's and the last one's; a request with the last one's is answered
and also gets this minute's. Only a client that receives at its address
learns its cookie, so a forged address cannot register an account, change
another player's friends or use a pair's relay. The runner drops a packet
from the server's address that does not carry its socket's nonce, so a
forged LPEER cannot send a player elsewhere and a forged RELAY cannot carry
pads.

Answers may be longer than their ask, since a listing carries attributes;
the cookie check is what stops a forged sender turning the server into an
amplifier.

## Xbox Live

The game's own Live menus talk to the same server, on the same socket and
port, in kinds 12 and up. Every packet is at most 1,200 bytes, except a
LIVE_RELAY's 1,200-byte body, and every request except LIVE_RELAY and
SEARCH_QOS and TV_PUBLISH carries a
request id which its answer echoes, so a lost answer is asked for again
rather than applied twice.

The periodic status line holds only counts:
`live: accounts 3, online 1, sessions 1, spectators 0, connects 0, pushes 0, friends 2,
requests 1, invites 0, mutes 0, stats 4, feedback 0, pairs 0, cache 1 (0 KiB),
relayed 0 (0 KiB), over the cap 0, bad cookies 0`. Per-event `live event:` lines
controlled by `--log-level` identify players only by gamertag and virtual
`10.x.x.x` address, never by public endpoint.

### Live packets

| Kind | From | Body | Answer |
| --- | --- | --- | --- |
| 12 LOGON | player, after each NONCE | the CHALLENGE's request, XUID, 32-byte answer, 64-hex build digest, title id, presence state, presence session id, gamertag length and 15 bytes | 13 LOGGED: request, result, the player's virtual address, the gamertag actually given |
| 14 SESSION_PUT | host | request, session id (zeros creates), 4 slot counts, attribute length and bytes | 15 SESSION_OK: request, result, session id, 16-byte key |
| 16 SESSION_DEL | host | request, session id; zero logs off | 25 DONE |
| 17 SEARCH | anyone | request, procedure (1), filter length and bytes | 18 RESULT, one per session |
| 19 FIND | anyone | request, session id | 18 RESULT |
| 20 CONNECT | either player | request, the other player's virtual address | 21 LPEER to both |
| 21 LPEER | server | the other's virtual address, public endpoint, LAN endpoint, the pair's 8-byte token, relay flag | — |
| 22 FRIENDS | anyone | request | 23 FRIEND, one per entry |
| 24 FRIEND_OP | anyone | request, op, XUID, answer, session id | 25 DONE |
| 25 DONE | server | request, result | — |
| 26 PUSH | server | type, XUID, session id | — |
| 27 MUTES | anyone | request | 28 MUTELIST: request, result, count, then the XUIDs |
| 29 FEEDBACK | anyone | request, XUID, type | 25 DONE |
| 30 STAT_WRITE | anyone | request, board, XUID, count (at most 64), then id, type and value per stat | 25 DONE |
| 31 STAT_READ | anyone | request, board, count, then the XUIDs | 32 STATROW, one per XUID |
| 32 STATROW | server | request, result, index, total, board total, XUID, gamertag, rank, count (at most 64), then the stats | — |
| 33 LEADERS | anyone | request, board, pivot XUID (0 = by rank), first rank, count | 32 STATROW, one per row |
| 34 LIVE_RELAY | either player of a Live pair | the other player's virtual address, then one guest datagram | 9 RELAY to that player: the datagram, with the sender's virtual address filled in |
| 35 CHALLENGE | player, before each LOGON, so every 5 s | request, XUID | 36 NONCE: request, 1 when the XUID has an account and 0 when it has none, 16-byte nonce |
| 37 MEMBERS | player in a session, when its game's player table changes and with every heartbeat | request, session id, count (at most 8), then the XUIDs in that table | none; the server keeps the list only from the session's host |
| 38 LAN_ENDPOINT | player, after its logon and with every heartbeat | request, the socket's LAN IPv4 address and port | none; never stored or logged |
| 39 SEARCH_QOS | a searcher, or the host it probes | the other player's virtual address, then the 5-byte QoS body (tag, entry, sequence, flags; flags bit 0 marks an answer); no request id, never cached | 39 SEARCH_QOS to that player, with the sender's virtual address in place of the target's |
| 40 LPEER6 | server | the other's virtual address, public family/address/port, LAN family/address/port, the pair's 8-byte token, relay flag (sent instead of LPEER when either player is IPv6) | — |
| 41 ED_CHALLENGE | player, before each ED_LOGON or ED_UPGRADE | request, Ed25519 XUID, legacy HMAC XUID (or 0) | 42 ED_NONCE: request, status (0 new, 1 known Ed25519, 2 upgrade HMAC in place), target XUID, 16-byte nonce, the server's 32-byte Ed25519 key, and its 64-byte signature of `doa2u-nonce`, the nonce, the request, the target XUID and status |
| 43 ED_LOGON | player, after ED_NONCE status 0 or 1 | the ED_CHALLENGE's request, XUID, 32-byte public key, 64-byte signature, then LOGON's digest, title id, presence state, presence session id, gamertag length and 15 bytes | 13 LOGGED |
| 44 HEARTBEAT | player logged on with ED_LOGON or ED_UPGRADE, every 5 s | request, XUID, presence state, presence session id | 13 LOGGED; access denied unless the account is online from this socket |
| 45 ED_UPGRADE | player, after ED_NONCE status 2 | the ED_CHALLENGE's request, legacy XUID, 32-byte public key, 64-byte Ed25519 signature, 32-byte HMAC under the old account key, then LOGON's digest, title id, presence state, presence session id, gamertag length and 15 bytes | 13 LOGGED; replaces the stored HMAC key with the public key in place |
| 46 CHAT | player or spectator in a session | request, session id, text length (1..180) and text bytes (server keeps printable ASCII) | 25 DONE to sender; 47 CHAT_MSG broadcast to unmuted session members |
| 47 CHAT_MSG | server | session id, sender XUID, 16-byte zero-padded gamertag, text length (1..180) and printable-ASCII text | — |
| 48 TV_LIST | anyone online | request | 49 TV_ROW, one per public session (active fights first, open or full) |
| 50 TV_WATCH | anyone online | request, session id, action (0 leave, 1 watch, 2 waitlist join, 3 waitlist leave/decline, 4 waitlist accept) | 51 TV_STATUS, plus cached TV_STATE / TV_FRAME header and TV_NOTIFY pushes |
| 52 TV_LOBBY_STATE | session host | request, session id, flags, fighter XUIDs, settings length and bytes, player count and entries | 53 TV_STATE fanned out to that session's spectators |
| 54 TV_PUBLISH | session host or member (active fighter) while spectators > 0 | session id, stream kind (0 header, 1 frame, 2 end), payload (no request id) | 55 TV_FRAME fanned out to that session's spectators (first frame marked for mid-round sync) |
| 56 TV_NOTIFY | server | session id, event (1 viewers/publisher, 2 lobby closed, 3 slot offer, 4 offer expired), value, extra, XUID | — |
| 57 TV_SCORE | session host, once a second while its game shows the fight | request, session id, round timer, then per side: character, life, max life | — (the 11 scoreboard bytes follow that session's TV_ROW attributes while it is fighting and the last one is at most 5 s old) |

A RESULT row is the session id, its key, the host's XUID, gamertag and
virtual address, the four slot counts and the attributes. A FRIEND row is the
XUID, gamertag, flags, title id and the friend's session id. PUSH types are 1
friends changed, 2 invite received and 3 invite answered; the client asks for
its friend list again and needs no acknowledgement. A list with no entries is
one row whose total is 0, so a reader always has a total.

A guest datagram is `D2GD`, a kind, the sender's four-byte virtual address,
its two-byte port and a body: kind 1 carries the game's payload, kind 2 is a
punch whose body is the pair's token, kind 3 a QoS probe and kind 4 the
runners' Opus voice (see [Xbox Live](xbox-live.md)). LIVE_RELAY names its receiver, so
the server forwards it as RELAY and fills in the sender's virtual
address; a datagram to anyone but a pair's other player is dropped. These
packets use the relay's per-pair and per-address caps instead of the Live
request rate, and they are never cached: a game repeats them legitimately.

### Accounts

A client makes three values from its 32-byte secret. The proof is SHA-256 of
`doa2u-live` and the secret. The key is SHA-256 of the proof. The XUID is the
type field 0x0009 followed by the first six bytes of the key. The secret and
the key never cross the wire, and the proof crosses it once for an account.

A logon is two requests under one request id:

1. CHALLENGE names the XUID. The server answers NONCE with 16 random bytes
   and whether it has an account for that XUID. The nonce belongs to that
   socket (its address and its nonce, as a cookie belongs to an address),
   that request id and that XUID, and lasts 10 s. A CHALLENGE said again
   while its nonce lasts gets the same nonce.
2. LOGON answers the nonce. The first LOGON that names a nonce uses it up,
   whatever the result, so a LOGON without a challenge, or with one that is
   used, expired or another socket's, is refused with access denied. The
   server keeps that first LOGON's answer with the nonce: the same LOGON
   said again, as a client does until it hears, gets the same answer while
   the nonce lasts, and changes nothing.

For an XUID with an account, the 32-byte answer is HMAC-SHA256, keyed by the
account's key, of the nonce, the kind byte (12) and every other field of the
LOGON body in order: the request id, the XUID, the build digest, the title
id, the presence state, the presence session id, the gamertag length and the
gamertag. The server makes the same HMAC from the key it holds, and any other
answer is refused with access denied, so the game shows a logon error.

For an XUID without an account, the answer is the proof itself. The server
checks that the XUID is that proof's, and registers the account with the
proof's SHA-256 as its key, its gamertag and the build digest. Search results
carry XUIDs, so this check keeps one player from claiming another's account
by guessing.

The client sends the proof to a server only until its first successful logon
there. After a LOGGED with success it adds the server, as `host:port` in
lowercase, to a list beside its identity file ([In the game](#in-the-game)).
When a NONCE from a listed server says the XUID has no account, the client
does not answer it: the logon fails with access denied, a heartbeat also
signs the player out, and one line on stderr names the server, the list and
the line to remove. A server that did lose the account is registered with
again only after the player removes its line from the list.

A heartbeat is a whole logon every 5 s, the CHALLENGE and the LOGON both;
20 s without one means the player is offline and their sessions leave the
search. The other design was a key agreed at the first logon that signs the
later requests. It only helps when every request is signed and counted
against replay, because every request after a logon is already tied to its
socket alone; a signed heartbeat among unsigned requests adds nothing.
Challenging each LOGON keeps one rule (no LOGON is taken without an answer to
a fresh nonce) and one path for the logon and the heartbeat on both sides.
The cost is a second round trip for each heartbeat. The client sends each
half again every 500 ms for up to 5 s, as it does any request, so a lost
packet is repeated inside the heartbeat instead of waiting for the next one.
The server times each heartbeat from its NONCE to the first LOGON that answers
it, from 1 to 1,000 ms (a resend is not timed), and keeps the median of an
account's last five in memory only; search uses it to order sessions created
together.

What a reader of the wire, or of the store, can do:

- A CHALLENGE, a NONCE, and the LOGON of an account that exists give nothing
  that logs anyone on. The answer fits one nonce, which only its own socket
  can use and which is gone once it is answered. Sent again from its own
  socket, the LOGON gets its first answer again while the nonce lasts,
  which changes nothing, and access denied after that.
- The LOGON that registers an XUID carries the proof. Whoever reads that one
  packet can make the key and log on as that account from then on. The
  client sends it when a NONCE says the XUID has no account, and only to a
  server that is not in its list, so the first registration with a server
  stays exposed to a reader of that packet.
- Someone who can read the client's packets and send it a NONCE as the
  server can say "no account" to be sent the proof. That works until the
  client's first successful logon on that server and not after it: the
  client withholds the proof from a listed server. The list names a server
  as the runner is configured, so the same server under another name or
  port is a new one until its first logon there.
- A server that no longer has an account (after an eviction, a lost store,
  or a restart without `--store`) looks the same to the client as that
  forged NONCE, so the logon fails until the player removes the server's
  line. The registration that follows shows the proof once more.
- That same person can pass a logon on. They ask for a challenge from their
  own socket under the player's request id and XUID, send the player its
  nonce as the server before the server's own arrives, and send the
  player's answer from their own socket. The answer fits the nonce and
  names no socket, so the server logs them on as the player and refuses the
  player's own LOGON. It gives no key: each logon and heartbeat takes
  another answer from the player. The client has nothing to check a NONCE
  against, so only a NONCE the server signs would close it
  ([Not done yet](#not-done-yet)).
- The server holds each account's key, in memory and in the store. Whoever
  reads the store can log on as every account in it. The key does not give
  the proof or the secret.
- The key is the same on every matchmaker a player uses, so a key or a proof
  learned on one opens that account on the others. An operator learns the
  proof of every account that registers with their matchmaker.
- When a proof or key is known to someone else, the only remedy is a new
  identity: a new secret, so a new XUID without the old one's friends and
  stats. The XUID fixes its key, so neither the player nor an operator can
  change the key of an account.

An Ed25519 account closes the registration, the forged NONCE and the store
([Ed25519 accounts](#ed25519-accounts)); a current client starts with one, and
falls back to the HMAC account above after 2.5 s without an ED_NONCE on an
unpinned server (so pre-Ed25519 servers stay reachable during rollout; once a
server's key is pinned, fallback is disabled).

#### Ed25519 accounts

The same secret gives an Ed25519 key pair: the seed is SHA-256 of
`doa2u-live-ed25519` and the secret, and a new account's XUID is 0x0009
followed by the first six bytes of SHA-256 of `doa2u-ed25519-xuid` and the
public key (domain-separated from HMAC proofs so publishing a public key cannot
squat the XUID via HMAC). An existing HMAC account on a server upgrades in
place on its first logon from a current client, keeping its existing XUID,
gamertag, friends, mutes and leaderboard stats while replacing its stored HMAC
key with the Ed25519 public key. Both sides implement RFC 8032 themselves
(`tools/ed25519.py`, with an optional `cryptography` fast path when installed,
and `recomp-runtime/ed25519.c`), and verification requires S below the group
order, canonical point encodings, and a non-small-order public key.

1. ED_CHALLENGE names both the Ed25519 XUID and the legacy HMAC XUID, and gets
   CHALLENGE's nonce with the same rules. When the server holds an account at
   the legacy XUID (and none at the Ed25519 XUID), ED_NONCE selects the legacy
   XUID with status 2 if it is still an HMAC account, or status 1 if it has
   already upgraded; otherwise it selects the Ed25519 XUID with status 0 (new)
   or 1 (known). ED_NONCE signs the nonce, request, selected XUID and status
   with the server's own key.
2. The client checks that signature and that the selected XUID is its own
   (matching the status). On its first logon to a server it accepts the key the
   answer names; after a successful logon it pins that key in the server list
   as `host:port` and the key in hex. An answer under another key, or with a
   bad signature, is dropped, so a forged ED_NONCE neither logs the player on
   nor ends the wait for the server's own.
3. For status 0 or 1, ED_LOGON carries the selected XUID, the public key and a
   signature of the nonce, the kind byte (43) and every other field in order.
   The server checks that a new XUID matches `doa2u-ed25519-xuid` of the key
   (or that an existing account—native or upgraded—is an Ed25519 account with
   that key), and verifies the signature; the nonce is used up as LOGON's is. A
   new XUID registers with the public key alone, so the server and its store
   hold nothing that logs on, and a server that lost the account is simply
   registered with again: no list line needs removing.
4. For status 2 (one-time upgrade), ED_UPGRADE carries the legacy XUID, the new
   Ed25519 public key, an HMAC under the old account key (covering the nonce,
   the server's public key, kind byte 45, the XUID, the new public key and the
   rest of the body—never sending the proof), and an Ed25519 signature over the
   same plus the HMAC. The server checks the HMAC first (before spending
   Ed25519 verify CPU), then verifies the Ed25519 signature, and atomically
   replaces the account's stored HMAC key with the public key (`auth: ed25519`).
   Once upgraded, the old HMAC key is removed from memory and the store, plain
   HMAC LOGONs for that XUID are refused, and every subsequent logon uses
   ED_LOGON and HEARTBEAT under the kept XUID.

An HMAC account never takes an ED_LOGON and an Ed25519 account never takes a
LOGON, whose HMAC its public key would otherwise key. Once logged on, the
client sends HEARTBEAT every 5 s instead of a whole logon. The server takes
it only from the socket that logged the account on, with the same socket
nonce, for that XUID, while the account is online, and answers LOGGED; it
signs nothing and checks no signature. Anything else is answered with access
denied, as after a server restart or a NAT rebind, and the client then logs
on afresh with ED_CHALLENGE; only a refusal of that logon signs the player
out.

A server that predates ED_CHALLENGE drops the kind. When an ED_CHALLENGE has
gone five sends (2.5 s) without an answer and no key is pinned for the server,
the client sends CHALLENGE under the same request id and logs on with the HMAC
account for the rest of the run (still accepting a late ED_NONCE before any
unsigned NONCE arrives). A server whose key is pinned never gets the
HMAC logon, so dropping its answers cannot force the older one there. An
earlier client still logs on to a current server with CHALLENGE and LOGON.

A store from before the challenge needs no change. It kept each account's
SHA-256 of the proof under the name `proof`, and that value is the key, so
such an account answers its first challenge and is not registered again; no
value that can be replayed is sent for it. What the earlier protocol showed
stays shown: it sent the proof in every LOGON, so anyone who read one of an
account's LOGONs then can make its key now. A reset would not help that
account. The server holds only the hash of the proof, which such a reader can
make too, so it cannot tell the owner from the reader, and a rule that let
the first of them set a new key would let the reader take the account from
its owner instead of sharing it. Such an account needs a new identity.

A client from before the challenge sends LOGON without CHALLENGE. It has no
nonce, so it gets LOGGED with access denied, registers nothing, and the game
shows a logon error; its packet still shows its proof to anyone who reads it.
A new client gets no answer to CHALLENGE from an earlier server, to which it
is an unknown kind, and its logon fails after 5 s. The version stays 2, so
the earlier client is answered with that error instead of with nothing.

A gamertag is unique among accounts: the server gives a taken one a digit, 1
to 9, and past those the XUID's own hex digits, so every player who sends the
default name gets one; LOGGED answers with the one it gave. A gamertag that
fails the profile-name check (`netplay_names.c`, mirrored in the server and
checked against it by `test_matchmaker.py`) becomes `PLAYER`. An account
whose gamertag came from the default name, or fails the check, takes the name
a later LOGON sends. A SESSION_DEL with a zero session id logs off at once:
the runner sends one when it quits, which takes its sessions out of the
search and shows it offline to friends.

Each account gets a virtual address `10.x.y.z`, unique among the accounts,
never 10.0.* or 10.255.*, which the game puts in the XNADDR's ina and
inaOnline. The matchmaker keeps it for the account, so friends and invites
still name it after a reconnect; a restart gives new ones. The game's MAC is
`00:50:F2` and the low three bytes of the HMAC XUID, even when the Ed25519
XUID logs on: the game encrypts each profile (`ups.dat`) under this MAC, so a
changed MAC makes it delete them. 0.7.2 used the Ed25519 XUID's bytes; a
profile that does not decrypt is tried once under that MAC.

### Sessions, search and joins

Creating a session makes its id and 16-byte key; updating names the id. The
four counts are `XOnlineMatchSessionCreate`'s: public filled, public open,
private filled, private open. The game's search record keeps the Live
service's order instead, public open, private open, public filled, private
filled, and `recomp-runtime/live_xapi.c` writes them that way. A session is
listed while it has an open public slot (slot 1 in the create order), its host
is online, its digest matches the searcher's and its attributes answer the
search's filters, newest first, at most 25. Of sessions created at the same
moment, one with a player in it comes first, then the one whose host has the
lower heartbeat round trip ([Accounts](#accounts)), then the one made first. A
session whose only open slot is private is invite-only: SEARCH does not list
it, and FIND answers it only for its host or a player holding a pending or
accepted invite from its host; anyone else gets `E_INVALIDARG`, as for a
session that is gone. Presence is the client's own claim, so naming the
session there opens nothing, and FIND only joins, so a player already in the
session does not need it. The friends list marks a session joinable when it
has an open slot and passes the same test. A host does not see its own
session in SEARCH. An invite still works when the session has filled. A
session goes when its host logs off with a zero session id, when its host is 20 s silent, and when the same account logs on from
another socket, which means the process that made it is gone; its invites go
with it.

The filters are the game's own. Quick Match and OptiMatch both send
procedure 1 with seven 16-byte records, which `online_match_search_start`
0x29f940 builds from OptiMatch's page, or from its own defaults for Quick
Match: each is an `XONLINE_ATTRIBUTE`, an id, a changed flag and an 8-byte
integer, in the guest's little-endian byte order. Id 0 makes the value an equality and 0xf00000 is the wildcard the
page writes for "any". The records are positional, and each slot names one
attribute of the session blob a host packs from `g_session_attributes` (`0xf24918`):

| Slot | Attribute | Meaning | The game's "any" |
| --- | --- | --- | --- |
| 0 | 0 | the mode, which every session writes as 3 | a wildcard record |
| 1 | 1 | a match setting the create page stores, 0 to 5 | a wildcard record |
| 2 | 2 | a second one, 0 or 1 | a wildcard record |
| 3 | 13 | the highest rank points the host takes | 19 |
| 4 | 14 | the lowest rank points the host takes | 0 |
| 5 | 15 | the voice setting | a wildcard record |
| 6 | 16 | the language | a wildcard record |

Quick Match passes no page, so it sends mode 3, the whole rank range 19..0
and a wildcard in every other slot, and lists what it always did. A session
answers a slot when the attribute it carries equals the record's value; a
session's own 0 for voice or language means it takes any, as the game's own
check in `online_search_filter_results` 0x2a4740 reads those two. The
searcher's rank range and the host's only have to meet. The RESULT total
counts the sessions that matched. A block that is not those seven records,
another procedure, or no block at all lists every session with an open public
slot, as before, and
a session that carries no attributes cannot be excluded by them.

The filters reach the server as the game writes them:
`recomp-runtime/live_xapi.c` forwards the guest's array and
`recomp-runtime/live_client.c` copies it into the packet unchanged, so a
client from before this rule gets the same filtered list without a change.

CONNECT picks the other player's account by virtual address, and only when
that player hosts a Live session from SESSION_PUT that is still alive, when
the two already have a pair from an earlier CONNECT, or when both are in the
same live session. The last case is a lobby's members reaching each other:
the game has the two fighters exchange lockstep and a spectator subscribe to
a fighter's state stream, and the host may not be fighting. The presence
finds the session (the in-session bit and XNKID that
`XOnlineNotificationSetState` gets from `0x2a1340`, set by
`online_session_join` on every join, which LOGON's heartbeat carries): both
must name the same session that SESSION_PUT still holds. The presence is only
the client's word, though, and the server never sees a join, so membership is
the host's: both must also be in the last MEMBERS the session's host sent.
No prior CONNECT pair with the host is required — after a server restart or
host change, members that already have a direct UDP path to the host do not
re-CONNECT to it — while requiring both players' own presence and the host's
MEMBERS list ensures a stranger cannot name the XNKID, and a host cannot list
a bystander, to learn an address. The host's runner reads its game's
own session table for it (`g_session_players`, `0xf096f8`, 8 slots of `0x5e`
bytes with the XUID at `+0x24`, and `g_session_player_count`, `0xf099ec`),
where `session_players_start` (`0x29ea90`) puts the host,
`session_add_joining_player` (`0x29eb80`) adds each player the game lets in
and `session_remove_player` (`0x29cd60`) takes one out. A stranger who
CONNECTs the host and names its XNKID, or a member of the host's other
session, is not in that list and cannot reach the lobby's members. A host
from before MEMBERS lists no one, so its members reach only the host. Otherwise CONNECT is dropped: virtual addresses are
sequential, so without this any account could make any online player reveal
their public endpoint. Joining a friend means CONNECTing to the host of the
friend's session, which hosts one. Both get an LPEER with the other's
endpoint and the pair's token, whichever side asks first, and then punch or
relay; a punch carries that token instead of the socket's nonce, which stays
with the server. The side that receives an LPEER it did not ask for CONNECTs
back, so both sides have asked. The pairing is by the two XUIDs, lasts 10
minutes past its last relayed packet or a CONNECT to a player who still hosts;
a listed member's heartbeat keeps only that member's pair with the host alive.
An address may open at most 16 (pairs others opened with its players do
not count, nor do pairs between members of one session, so a lobby behind one
router does not fill it); `--relay-only` zeroes both endpoints and sets the
relay flag. Two lobby members who answer each other are a full pair, so a
match between them can write its results. The LAN endpoint is the one the
other player's last LAN_ENDPOINT gave (restricted to private, CGNAT, or
link-local IPv4 addresses), and only when both players share one
public IPv4 address and the server does not relay-only; otherwise it stays
zero, so a LAN address never reaches a player behind another router (note that
subscribers behind the same carrier-grade NAT can share one public IPv4
address). A token belongs to one pairing: once it expires, another
CONNECT makes a new pair and a new token.

A search result has no pair, so its QoS probes go through SEARCH_QOS. The
server forwards a probe only to an online host of the same build with a
session the searcher may join (a public open slot or a live invite), and
forwards the host's answer only to a probe it forwarded in the last 5 s.
Neither side learns the other's endpoint, so the measured round trip includes
the detour through the matchmaker (an upper bound when direct punching succeeds
later). An address sends at most 150 probes a second and keeps at most 150
pending probes per searcher, so 25 listed hosts take their 5 probes each; valid
host answers to pending probes do not consume the host's probe cap. A host's
runner answers outside a fight; a host that does not answer keeps the shipped
50 ms.

### Friends, invites, mutes and rankings

`FRIEND_OP` ops are 1 request, 2 answer a request, 3 remove, 4 game invite, 5
revoke an invite and 6 answer an invite. A request in both directions makes
friends at once. The friend flags are the game's: online, playing, joinable,
sent or received request, sent or received invite, invite accepted or
rejected. An invite names the inviter's own session. An unanswered invite
stays until it is revoked, expires (ten minutes) or its session ends. Answering
it tells the inviter which way it went, and the answered invite stays, so the
inviter's list shows the answer, until it expires or its session ends; it can
no longer be revoked.

A Live mutelist has no request that adds a name in the game's API, so the
server only serves what the store holds or a test sets: the game reads it at
logon and aborts the logon when it fails, so it always answers.

Feedback counts each sender once per target and type, at most
`MAX_FEEDBACK_KINDS` types a target, and the senders are kept in the store; a
type keeps at most `MAX_FEEDBACK_COUNT` senders, so a flood cannot grow it
without bound. The status log shows only the total number of senders, not the
per-target or per-type counts.

Stats may be written for oneself, or for the other player of a pairing in
which both sides CONNECTed, for six hours from when the second of them
connected, as the game writes both fighters' results at the end of a match.
One side's CONNECT is only an introduction, and a repeated CONNECT does not
move those six hours later; a rematch in a new pairing starts them again. A
session id a client chooses at LOGON does not authorize a write, since search
results show it.

A board ranks by its score stat, -2 (`XONLINE_STAT_RATING`), as a signed
number, highest first, ties to the lower XUID; a double is compared as its
value. The game writes -2 on every ranking board (`ranking_write_stats_board`
`0x297e60`, and the other `ranking_write_*_board` writers), so the id-0
profile byte that was ranked before is never the score. A row whose write
carried no -2 still appears, after every row that has one, by its
lowest-numbered stat id as before.

A row exists only once a write carried a stat: an empty write answers success
and stores nothing, so it takes neither one of the account's boards nor a
place in a ranking. A player with no row reads as no data, not as zeros: a
`STATROW` for them carries their XUID, count 0 and no stat at all, and the
game reads a stat entry left at type 0 as nothing
(`ranking_row_to_profile_counters` `0x29b590`, `ranking_profile_load_from_rows`
`0x29b730`). The game pre-fills each entry's type from its group before a read
(`ranking_stat_entries_init` `0x294510`), so `recomp-runtime/live_xapi.c` writes
type 0 for every requested stored id the row has no value for, as the retail
service did; an untouched entry would read as a real zero. The ids it derives
itself are the exception: the score (-2) reads as an INT64 0 when the row has
none, and that zero is what `live_ranking_record_is_new_best` compares against
for the empty pivot row below.

A `LEADERS` ask that names a pivot XUID with no row on an offline record
board (Time Attack, the shortest victory and Survival: boards 7, 8 and 15 to
30) still gets one row for it, with no stats, its rank at the end of the board and the
board's own total, so the game can compare against it. That row is what makes
Survival and Time Attack records upload: with no row for the local XUID
`live_ranking_record_is_new_best` (`0x2b4ca0`) answers 4 and
`live_ranking_resume_update` (`0x2b5010`) never queues the record, which the
game showed as "unable to renew your best record". The ask without a pivot
lists the same rows as before, so an older client sees no change. Other
boards get no such row, so their pages do not list a player with 0 points.

The character usage and win rate pages read only rank 1 of boards 31 to 34
and 39 to 42 (all regions, NTSC-U, Japan and the rest;
`live_ranking_page_decode_rows` `0x2b6740`). No player writes them: on Live
an admin page (`live_ranking_page_update` `0x2b7110`) read every row of 35 to
38 and 43 to 46, added up stats 0..29 (each character's picks, then its wins)
and uploaded the totals as its own row. The server builds that row itself on
every `LEADERS` ask for one of these boards: XUID 0, rank 1, stats 0..29 as
32-bit sums of every account's row on the matching source board (each row
adds at most 65,535 per stat, so one account cannot pin a total at its limit,
though rows are client-written and one can still outweigh honest ones; the sums
are kept until that board is written or an account holding a row is evicted), stat 30 the
packed date and -2 the decimal `YYYYMMDDhhmmss` time, both in UTC, as
`live_ranking_page_upload_own_row` (`0x2b6140`) wrote them. The game writes
43 and one of 44 to 46 at each match's end
(`ranking_write_character_stats_board`); nothing writes 35 to 38, so 31 to 34
stay empty. A board with nothing to add up answers total 0, and an ask past
rank 1 gets no row.

Board 47 is the reliability board (`ranking_write_reliability_board`
`0x2979b0`): ids 0..3 and 8 are set, and ids 4..7 read four globals that
`ranking_profile_state_init` (`0x298190`) copies from a second argument its
only caller never passes, so they take whatever the stack slot holds (the data
it points at is zero in the XBE and nothing writes it). They carry nothing.
Do not rank by them.

A stat is 11 bytes on the wire: the id as two bytes (so the negative pseudo
ids are their two's complement, -2 = 0xfffe), the type in one and the value as
a signed 64-bit number. The game's largest RANKINGS group is group 7 with 62
entries: ids 0..59, the score -2 and the rank -1. A write carries the group
without -1, so 61 entries, and fits one STAT_WRITE packet: 22 bytes of header,
nonce and cookie, 17 of request, board, XUID and count, then 671 for the
stats, 710 in all. A read or leaderboard row is also one packet: 14 bytes of
header and nonce, 43 of body down to the count, then 11 per stat, 728 for
group 7's 61 stored stats and 761 at the 64-stat cap. Both are under 1,200, so
a write is never split and STATROW already sends one row per answer (`index`
and `total` track them); a resent write is the same request id and changes
nothing twice.
Of the negative ids only -2 is stored, as an ordinary int64, because the game
writes it like any other stat; -1 comes from the row's rank and -3 from its
gamertag, so the client fills those two from the row's fields.

### Caps

A Live packet over 1,200 bytes, a body whose length fields do not match and
an unknown kind get no answer; a LIVE_RELAY's body may be 1,200 bytes, as a
RELAY's is, so that packet is 1,222 at most. Per address the server
takes 100 Live packets between its once-a-second sweeps and sends 256 KiB of
answers (a request is small and its answer may be 100 rows of stats; past
that the answer is dropped and the client's resend gets it later), and
registers 4 new accounts a minute and 16 a day (the day counts accounts
made, not refused attempts); a player's requests are 2 a second at most, so
only a flood meets those. A nonce is kept for its 10 s, with its LOGON's
answer once it has one: 32 for an address, whose oldest makes room for a new
one, and 12,288 in all, where the oldest of all makes room. A heartbeat every
5 s keeps two of a player's, so a full account table of players online keeps
8,192 and leaves a third of the total free. A
LOGON whose nonce went that way is refused, and a heartbeat refused signs its
player out, so the share of an address keeps a flood's cost with the
addresses that flood: filling what players leave free takes 128 of them, and
the oldest it then drops are mostly nonces already answered. A LIVE_RELAY is not one of those
100: it has the relay's caps, 250 a second for a pair direction and 500 for
an address, and an address may open 16 pairs. The rest are
per entry: 4,096 accounts, 4 sessions per account and 4,096 sessions,
672-byte attributes, 512-byte filters, 25 search results, 100 friends and
pending requests, 250 mutes (147 fit one MUTELIST packet, so it is cut
there), 48 boards per account (the game's whole 0..47 board range; a board
only counts once a write carried a stat), 256 board
rankings cached (the oldest makes room), 16 feedback types per target with
at most `MAX_FEEDBACK_COUNT` senders each, 64 stats per write and 64 per
account and board (a full group-7 write is 61; the game reads back its
62 entries, the last a rank the client makes from the row), 100 XUIDs per
read, 100 leader rows. An invite lasts 10 minutes and an unanswered friend
request a week. When the account table is full, a new
XUID drops the account that has been offline longest, those without stats or
friends first, with everything that names it:
friendships in both directions, pending requests and invites, stats rows,
feedback, mutes, Live pairings and cached rankings. If every account is
online, the new account is refused. Those caps are per address, so filling
the table takes 256 addresses at the daily cap, or 256 days from one;
a flood that gets there costs the evicted players the data the file held for
them. A repeated request id from the same
socket and nonce gets its first answer again for 60 s, which is what makes a
resent SESSION_PUT one session and a resent FEEDBACK one count. At most
2,048 answers are cached, 64 of them from one address, whose oldest answer
makes room for its newest; past the total a request is answered but not
kept, so a resend past it is applied again. An empty answer is never cached,
so its resend is tried afresh, and neither is CONNECT: applying it twice
changes nothing, its LPEERs must name the endpoints as they are now, and its
resends then meet the CONNECT cap. Nor are CHALLENGE and LOGON: a nonce's
own entry repeats it and its LOGON's answer, so a logon never depends on
room in this cache. The same holds for ED_CHALLENGE and ED_LOGON, and
HEARTBEAT is answered afresh, as it says whether the account is online now.
An IPv4 address or IPv6 `/48` gets 10 Ed25519 signatures and checks between
sweeps (capped at 40 across the whole server per second; an ED_CHALLENGE resend
reuses its cached signature without re-signing), and past that its ED_CHALLENGE
or ED_LOGON gets no answer and is asked again by the client 500 ms later; a
logon needs two. Account creation is also capped per IPv4 address or IPv6
`/48`.

### What Live stores

Without `--store` everything is in memory and a restart forgets it. With
`--store PATH` one JSON file holds:

- the server's Ed25519 seed (`server_key`), which signs every ED_NONCE and
  which clients pin, so a restart keeps it. A server without a store makes a
  new one each start, and clients that pinned the old one refuse it;
- each account's XUID, its key (for an HMAC account the hex SHA-256 of its
  proof, under the name `proof` as earlier stores have it; for an Ed25519
  account `auth` is `ed25519` and `pubkey` holds its public key), its
  gamertag, title id and when
  it was last heard, as wall clock time. The proof itself is never written,
  and neither is a client's address. An HMAC account's key is what answers a
  challenge, so whoever can read the file can log on as those accounts, and
  sign as the server
  ([Accounts](#accounts)): keep it readable by the server's user alone. A
  store from before the last-heard field existed, or holding the old
  loop-clock seconds, loads its accounts as heard now;
- friends as pairs of XUIDs, and pending friend requests the same way plus
  when each was made;
- invites: session id, from, to, when it was made and the answer once there
  is one;
- each player's mute list, as pairs of XUIDs;
- feedback: each target's XUID and, for every type it received, the XUIDs of
  its senders;
- stats: board, XUID and its entries.

Sessions, addresses, keys, presence, Live pairings and the CONNECT
times that allow writing another player's stats are not written. The file is
written to a fresh temporary file beside it at most every 30 s and at exit,
flushed and synced to the disk there, and renamed over `PATH`, so a crash
leaves the last good file; a write that fails is reported on stderr and
removes its temporary file, and the last good file stays. On POSIX systems
the new file is owner-only (`0600`), so a store the server did not create
that way is narrowed on its next save. A missing file is no error; a damaged,
unreadable, or future-version store (or one with a malformed `server_key`) is
reported on stderr and never overwritten, and `serve()` refuses to start until
the operator repairs or removes it.

### In the game

The Live client in `recomp-runtime/live_client.c` sends those kinds through
the transport's socket: a request goes out again every 500 ms and fails after
5 s, a logon is an ED_CHALLENGE and then the ED_LOGON that answers its
ED_NONCE (CHALLENGE and LOGON with the HMAC account), a logged-on player
sends HEARTBEAT every 5 s with its presence (the HMAC account logs on again
instead), a PUSH
makes it ask for its friend list again, and while the game keeps its friends
enumerate task open and polls it, the list is asked for again every 10 s, because the server
reports a friend's presence and session only when asked. A refresh that fails keeps the last list and tries again
in the next period; between queries the task re-reads the list each frame. An LPEER becomes the
peer intro the transport punches with. A game datagram to a paired player goes
out as a LIVE_RELAY that names that player's virtual address, and the server
sends it on as RELAY. The transport owns the request's nonce and cookie and
the one retry a COOKIE answer asks for; the client fills in only the magic,
version, kind and body. The LOGON carries DOA2U's title id, `0x54430006`,
from the XBE certificate (VA `0x10184` + 8), so a friend row names the title a
friend logged on with. It logs on with `recomp-runtime/live_identity.c`'s
secret, `<storage>/live-identity.bin` (or the file `RECOMP_LIVE_IDENTITY`
names), and the name of the newest game profile, cut to 15 bytes, or
`PLAYER` when that name fails the same check as profile names. The servers
that account has logged on to are listed in the same folder, in a text file
with the identity file's name and `.servers.txt` after it
(`live-identity.bin.servers.txt`), one `host:port` a line; a server in it is
never sent the proof again ([Accounts](#accounts)). A server an Ed25519 logon
succeeded on has a `host:port` line with its key in hex after a space, which
pins that key ([Ed25519 accounts](#ed25519-accounts)). Making a new identity
removes the list. The server is
the built-in one; `RECOMP_LIVE_SERVER=host:port` overrides it, with host
names allowed, and a bare `host` keeps the built-in server's port. The
server's name is looked up from the game's first request on, not at start,
so a player who never opens DOA ONLINE sends nothing. The lookup runs on a
thread of its own, because it can take seconds and requests come from the
frame thread: the first request starts it, and the socket opens and a
request goes out with the first one sent after the name is found, which is
the client's resend 500 ms later. A lookup that fails is tried again 5 s
after it began. An address in place of a name needs no lookup.

## Not done yet

- The default server is one small VM. While it is down, a client cannot log
  on or list sessions, and its requests fail after 5 s.
- Punching has only been tested on one machine, not through real routers.
- The HMAC account, which a client uses only with a server that predates
  ED_CHALLENGE, keeps its weaknesses ([Accounts](#accounts)): the LOGON that
  registers an XUID carries its proof, the server and its store hold every
  such account's key, a forged "no account" NONCE gets the proof at a first
  registration, and the client cannot tell the server's NONCE from a forged
  one. An Ed25519 account has none of them
  ([Ed25519 accounts](#ed25519-accounts)); an existing HMAC account upgrades in
  place via ED_UPGRADE on its first logon from a current client (though if its
  proof was already exposed under the pre-challenge protocol, the server cannot
  tell the owner from a reader before the first upgrade).
- An Ed25519 key is pinned on first use: someone who answers a player's very
  first logon to a server can have their own key pinned, and a server
  operator who replaces the key (or runs without `--store`) is refused until
  the player removes the server's line.
- Only the logon is authenticated. Each later request is tied to its socket
  by the address and the cookie, and nothing is encrypted. Someone who can
  read a logged-on player's packets and send from that player's address can
  act as the player while the session lasts, but cannot log on after it.
- A flood from many addresses can fill the 4,096-account table, and a new
  account then evicts the player offline longest with their friends, stats
  and mutes. The caps are per address, so it takes at least 256 of them,
  and eviction prefers accounts with no stats or friends; a global cap or
  keeping evicted rows would close it.
- Two scripted runners on one machine have run logon, Quick Match, the lobby
  and Team Battle fights end to end against a local matchmaker
  ([Xbox Live](xbox-live.md)); cross-machine Live play over the public
  matchmaker has only run in unit tests, not end to end.
  Mutes can only be set in the file, since the game's Live API has no page
  that adds one.
