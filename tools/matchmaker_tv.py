# SPDX-License-Identifier: GPL-3.0-or-later
"""DOA TV: slotless public lobby spectating, on-demand msg10 fan-out, and waitlist slot holds.

Extracted from matchmaker.py (mirroring matchmaker_store.py) so LiveSession and
Matchmaker keep a single typed TvSession / MatchmakerTv boundary instead of
scattering spectator state across the core matchmaker.
"""
import struct

# Packet kinds 48..57 (big-endian wire framing, matching recomp-runtime/matchmaker_wire.h).
(TV_LIST, TV_ROW, TV_WATCH, TV_STATUS, TV_LOBBY_STATE, TV_STATE, TV_PUBLISH, TV_FRAME, TV_NOTIFY,
 TV_SCORE) = range(48, 58)

TV_MAX_SPECTATORS = 16  # slotless spectators per public lobby
TV_SPECTATORS_PER_ADDRESS = 4  # prevents one address amplifying fan-out traffic
TV_MAX_SPECTATORS_GLOBAL = 256  # global concurrent slotless spectators
TV_PUBLISH_PER_SECOND = 25  # msg10 runs at 12 pkt/s; headroom for header + end packets
TV_PUBLISHER_SILENT = 1.5  # seconds before failover to the other fighter
TV_OFFER_SECONDS = 10.0  # slot reservation hold while #1 waitlisted spectator confirms
TV_ACCEPT_SECONDS = 10.0  # grace window after accept while real FIND + join completes
TV_MAX_SETTINGS = 64  # DOA2U type-14 settings record is 49 bytes
TV_MAX_PAYLOAD = 512  # largest DOA2U msg10 record is 413 bytes + 3-byte datagram header
TV_MAX_PLAYERS = 8  # g_session_players slots
TV_SCORE_SECONDS = 5.0  # a host sends its scoreboard each second; an older one is not shown

TV_FLAG_IN_FIGHT = 0x01
TV_FLAG_RESERVED = 0x02
TV_STATUS_CLOSED = 0x02

TV_ACTION_LEAVE = 0
TV_ACTION_WATCH = 1
TV_ACTION_WAITLIST_JOIN = 2
TV_ACTION_WAITLIST_LEAVE = 3
TV_ACTION_WAITLIST_ACCEPT = 4

TV_STREAM_HEADER = 0
TV_STREAM_FRAME = 1
TV_STREAM_END = 2
TV_FRAME_FIRST = 0x01  # first frame delivered to a viewer; client sets msg10 bit 31 for instant sync

TV_EVENT_VIEWERS = 1
TV_EVENT_CLOSED = 2
TV_EVENT_SLOT_OFFER = 3
TV_EVENT_OFFER_EXPIRED = 4

# Wire structs.
TV_LIST_BODY = struct.Struct(">I")  # request
TV_ROW_HEAD = struct.Struct(">IIBB")  # request, hresult, index, total
TV_ROW_BODY = struct.Struct(">8s16sQ16sI4IBBBB16s16sH")  # session + fight/viewer/waitlist metadata + attr len
TV_WATCH_BODY = struct.Struct(">I8sB")  # request, kid, action
TV_STATUS_BODY = struct.Struct(">II8sBBBBB")  # req, hresult, kid, spectators, max, waitlist_pos, offer_s, flags
TV_LOBBY_STATE_HEAD = struct.Struct(">I8sBQQHB")  # req, kid, flags, fighter0, fighter1, settings_len, player_count
# kid, flags, spectators, waitlist_pos, offer_s, public_open, fighter0, fighter1, settings_len, player_count
TV_STATE_HEAD = struct.Struct(">8sBBBBBQQHB")
TV_PLAYER_ENTRY = struct.Struct(">QI16sB")  # xuid, virtual_ina, gamertag, player_flags
TV_PUBLISH_HEAD = struct.Struct(">8sBH")  # kid, stream_kind, payload_len
TV_FRAME_HEAD = struct.Struct(">8sBBH")  # kid, stream_kind, frame_flags, payload_len
TV_NOTIFY_BODY = struct.Struct(">8sBBBQ")  # kid, event, value, extra, xuid
# timer, then per side: character, life, max life. Rows carry it after the attributes,
# where a runner without it stops reading.
TV_SCORE_TAIL = struct.Struct(">BBhHBhH")
TV_SCORE_BODY = struct.Struct(">I8s")  # request, kid; then TV_SCORE_TAIL


def live_tv_list_ok(body):
    return len(body) == TV_LIST_BODY.size


def live_tv_watch_ok(body):
    return len(body) == TV_WATCH_BODY.size and body[TV_WATCH_BODY.size - 1] <= TV_ACTION_WAITLIST_ACCEPT


def live_tv_lobby_state_ok(body):
    if len(body) < TV_LOBBY_STATE_HEAD.size:
        return False
    _req, _kid, _flags, _f0, _f1, settings_len, count = TV_LOBBY_STATE_HEAD.unpack_from(body)
    return (settings_len <= TV_MAX_SETTINGS and count <= TV_MAX_PLAYERS and
            TV_LOBBY_STATE_HEAD.size + settings_len + count * TV_PLAYER_ENTRY.size == len(body))


def live_tv_score_ok(body):
    return len(body) == TV_SCORE_BODY.size + TV_SCORE_TAIL.size


TV_CHECKS = {
    TV_LIST: live_tv_list_ok,
    TV_WATCH: live_tv_watch_ok,
    TV_LOBBY_STATE: live_tv_lobby_state_ok,
    TV_SCORE: live_tv_score_ok,
}


class TvSession:
    """Per-session DOA TV state attached as session.tv."""

    def __init__(self, now):
        self.spectators = {}  # viewer XUID -> bool (needs_first_frame)
        self.waitlist = []  # ordered viewer XUIDs waiting for an open public slot
        self.reserved_xuid = None
        self.reserved_until = 0.0
        self.reserved_accepted = False
        self.pending_join_xuid = None  # cleared on next host SESSION_PUT so MEMBERS cannot re-offer a taken slot
        self.flags = 0  # bit 0: in_fight
        self.fighter0_xuid = 0
        self.fighter1_xuid = 0
        self.settings = b""
        self.players = ()  # tuple of (xuid, ina_int, gamertag_bytes16, flags)
        self.header = None  # cached msg10 header bytes (subtype 2/3) while in_fight
        self.score = b""  # the host's latest TV_SCORE_TAIL while in_fight
        self.score_at = 0.0
        self.publisher_xuid = None
        self.publisher_seen = 0.0
        self.publish_second = int(now)
        self.publish_count = 0

    def clear_reservation(self):
        self.reserved_xuid = None
        self.reserved_until = 0.0
        self.reserved_accepted = False

    def has_reservation(self, now):
        return self.reserved_xuid is not None and self.reserved_until > now

    def publish_tick(self, now):
        if int(now) != self.publish_second:
            self.publish_second, self.publish_count = int(now), 0
        self.publish_count += 1
        return self.publish_count

    def waitlist_pos(self, xuid):
        if self.reserved_xuid == xuid:
            return 1
        try:
            idx = self.waitlist.index(xuid)
        except ValueError:
            return 0
        return idx + (2 if self.reserved_xuid is not None else 1)

    def offer_seconds(self, xuid, now):
        if self.reserved_xuid == xuid and self.reserved_until > now:
            return max(1, min(255, int(self.reserved_until - now + 0.999)))
        return 0


class MatchmakerTv:
    """Owns all DOA TV viewer indexes, waitlist holds, and msg10 fan-out for a Matchmaker."""

    def __init__(self, mm, *, header, online, padded, ina_bytes, hresult_ok, e_fail, e_invalidarg,
                 e_accessdenied, max_results, max_attributes, asked):
        self.mm = mm
        self.header = header
        self.online = online
        self.padded = padded
        self.ina_bytes = ina_bytes
        self.HRESULT_OK = hresult_ok
        self.E_FAIL = e_fail
        self.E_INVALIDARG = e_invalidarg
        self.E_ACCESSDENIED = e_accessdenied
        self.MAX_RESULTS = max_results
        self.MAX_ATTRIBUTES = max_attributes
        self.ASKED = asked
        self.watching = {}  # viewer XUID -> (kid, ip_str) for O(1) cleanup
        self.by_address = {}  # ip_str -> set of watching XUIDs

    @property
    def spectator_count(self):
        return len(self.watching)

    def _drop_index(self, xuid):
        entry = self.watching.pop(xuid, None)
        viewer = self.mm.accounts.get(xuid)
        if viewer is not None:
            viewer.spectating_kid = bytes(8)
        if entry is None:
            return None
        kid, ip = entry
        at_ip = self.by_address.get(ip)
        if at_ip is not None:
            at_ip.discard(xuid)
            if not at_ip:
                del self.by_address[ip]
        return kid

    def notify_one(self, xuid, kid, event, value, extra, ref_xuid, now):
        target = self.mm.accounts.get(xuid)
        if target is None or not self.online(target, now):
            return []
        self.mm.pushes += 1
        return [(self.header(TV_NOTIFY) + target.nonce +
                 TV_NOTIFY_BODY.pack(kid, event, value & 0xff, extra & 0xff, ref_xuid), target.endpoint)]

    def pick_publisher(self, session, now, exclude=None):
        tv = session.tv
        if not tv.spectators:
            tv.publisher_xuid = None
            return 0
        cur = tv.publisher_xuid
        cur_acc = self.mm.accounts.get(cur) if cur is not None else None
        if (cur is not None and cur != exclude and cur_acc is not None and self.online(cur_acc, now) and
                (not session.members or cur in session.members or cur == session.host.xuid) and
                (tv.publisher_seen == 0.0 or now - tv.publisher_seen <= TV_PUBLISHER_SILENT)):
            return cur
        candidates = []
        for xuid in (tv.fighter0_xuid, tv.fighter1_xuid, session.host.xuid):
            if xuid and xuid not in candidates:
                candidates.append(xuid)
        for xuid in sorted(session.members):
            if xuid not in candidates:
                candidates.append(xuid)
        # Try non-excluded candidates first so a silent publisher fails over to the other fighter.
        ordered = [x for x in candidates if x != exclude] + ([exclude] if exclude in candidates else [])
        for xuid in ordered:
            account = self.mm.accounts.get(xuid)
            if (account is not None and self.online(account, now) and
                    (not session.members or xuid in session.members or xuid == session.host.xuid)):
                tv.publisher_xuid = xuid
                tv.publisher_seen = now
                return xuid
        tv.publisher_xuid = None
        return 0

    def notify_lobby_viewers(self, session, now, exclude_publisher=None):
        tv = session.tv
        publisher = self.pick_publisher(session, now, exclude=exclude_publisher)
        count = len(tv.spectators)
        recipients = {session.host.xuid}
        for xuid in (tv.fighter0_xuid, tv.fighter1_xuid, publisher):
            if xuid:
                recipients.add(xuid)
        if exclude_publisher:
            recipients.add(exclude_publisher)
        out = []
        for xuid in sorted(recipients):
            out.extend(self.notify_one(xuid, session.kid, TV_EVENT_VIEWERS, count, 0, publisher, now))
        return out

    def state_packet(self, session, viewer, now):
        tv = session.tv
        # A viewer who just backed out of this lobby can still be in the host's
        # last state; the shadow roster must never seat them as a player.
        players = [p for p in tv.players if p[0] != viewer.xuid][:TV_MAX_PLAYERS]
        fighter0 = 0 if tv.fighter0_xuid == viewer.xuid else tv.fighter0_xuid
        fighter1 = 0 if tv.fighter1_xuid == viewer.xuid else tv.fighter1_xuid
        if not players:
            players = ((session.host.xuid, self.ina_bytes(session.host.ina),
                        self.padded(session.host.gamertag, 16), 0x80),)
        settings = tv.settings[:TV_MAX_SETTINGS]
        flags = tv.flags & TV_FLAG_IN_FIGHT
        if tv.has_reservation(now):
            flags |= TV_FLAG_RESERVED
        public_open = min(255, session.effective_public_open(now))
        body = TV_STATE_HEAD.pack(
            session.kid, flags, len(tv.spectators), tv.waitlist_pos(viewer.xuid),
            tv.offer_seconds(viewer.xuid, now), public_open,
            fighter0, fighter1, len(settings), len(players),
        ) + settings + b"".join(TV_PLAYER_ENTRY.pack(*p) for p in players)
        return (self.header(TV_STATE) + viewer.nonce + body, viewer.endpoint)

    def unwatch(self, xuid, now, advance=True):
        kid = self._drop_index(xuid)
        if kid is None:
            return []
        session = self.mm.sessions.get(kid)
        if session is None:
            return []
        tv = session.tv
        tv.spectators.pop(xuid, None)
        if xuid in tv.waitlist:
            tv.waitlist.remove(xuid)
        pushes = []
        if tv.reserved_xuid == xuid:
            tv.clear_reservation()
            if advance:
                pushes.extend(self.advance_waitlist(session, now))
            else:
                tv.pending_join_xuid = xuid
        pushes.extend(self.notify_lobby_viewers(session, now))
        return pushes

    def on_session_deleted(self, session, now):
        tv = session.tv
        pushes = []
        for xuid in list(tv.spectators):
            self._drop_index(xuid)
            if now is not None:
                pushes.extend(self.notify_one(xuid, session.kid, TV_EVENT_CLOSED, 0, 0, 0, now))
        tv.spectators.clear()
        tv.waitlist.clear()
        tv.clear_reservation()
        tv.pending_join_xuid = None
        return pushes

    def on_members_changed(self, session, now):
        tv = session.tv
        pushes = []
        consumed_reservation = tv.reserved_xuid is not None and tv.reserved_xuid in session.members
        if consumed_reservation:
            tv.pending_join_xuid = tv.reserved_xuid
            tv.clear_reservation()
        if tv.publisher_xuid is not None and tv.publisher_xuid not in session.members:
            tv.publisher_xuid = None
            pushes.extend(self.notify_lobby_viewers(session, now))
        if not consumed_reservation and tv.pending_join_xuid is None:
            pushes.extend(self.advance_waitlist(session, now))
        return pushes

    def advance_waitlist(self, session, now):
        tv = session.tv
        if not session.public_session or session.slots[1] <= 0 or tv.has_reservation(now):
            return []
        while tv.waitlist:
            candidate = tv.waitlist.pop(0)
            viewer = self.mm.accounts.get(candidate)
            if candidate in tv.spectators and viewer is not None and self.online(viewer, now):
                tv.reserved_xuid = candidate
                tv.reserved_until = now + TV_OFFER_SECONDS
                tv.reserved_accepted = False
                return self.notify_one(candidate, session.kid, TV_EVENT_SLOT_OFFER,
                                       int(TV_OFFER_SECONDS), 1, 0, now)
        return []

    def sweep(self, now):
        pushes = []
        for xuid in list(self.watching):
            viewer = self.mm.accounts.get(xuid)
            if viewer is None or not self.online(viewer, now):
                pushes.extend(self.unwatch(xuid, now))
        for session in self.mm.sessions.values():
            tv = session.tv
            if tv.reserved_xuid is not None and tv.reserved_until <= now:
                expired_xuid, was_accepted = tv.reserved_xuid, tv.reserved_accepted
                tv.clear_reservation()
                if not was_accepted:
                    pushes.extend(self.notify_one(expired_xuid, session.kid, TV_EVENT_OFFER_EXPIRED, 0, 0, 0, now))
                pushes.extend(self.advance_waitlist(session, now))
            if (tv.spectators and (tv.flags & TV_FLAG_IN_FIGHT) and tv.publisher_xuid is not None and
                    tv.publisher_seen > 0.0 and now - tv.publisher_seen > TV_PUBLISHER_SILENT):
                silent = tv.publisher_xuid
                pushes.extend(self.notify_lobby_viewers(session, now, exclude_publisher=silent))
        return pushes

    def _fighter_tag(self, session, xuid):
        if not xuid:
            return b""
        for pxuid, _ina, tag, _pflags in session.tv.players:
            if pxuid == xuid:
                return tag.rstrip(b"\0")
        account = self.mm.accounts.get(xuid)
        return account.gamertag if account is not None else b""

    def handle_list(self, body, nonce, sender, now):
        req = TV_LIST_BODY.unpack(body)[0]
        me = self.mm.online_at(sender, now)
        if me is None:
            return [(self.header(TV_ROW) + nonce + TV_ROW_HEAD.pack(req, self.E_ACCESSDENIED, 0, 0), sender)]
        rows = [
            s for s in self.mm.sessions.values()
            if s.digest == me.digest and s.public_session and self.online(s.host, now) and s.host is not me
        ]
        rows.sort(
            key=lambda s: (
                1 if (s.tv.flags & TV_FLAG_IN_FIGHT) else 0,
                max(s.slots[0] + s.slots[2], len(s.tv.players)),
                len(s.tv.spectators),
                s.born,
            ),
            reverse=True,
        )
        rows = rows[:self.MAX_RESULTS]
        if not rows:
            return [(self.header(TV_ROW) + nonce + TV_ROW_HEAD.pack(req, self.HRESULT_OK, 0, 0), sender)]
        answers = []
        for index, session in enumerate(rows):
            tv = session.tv
            attributes = session.attributes[:self.MAX_ATTRIBUTES]
            flags = tv.flags & TV_FLAG_IN_FIGHT
            if tv.has_reservation(now):
                flags |= TV_FLAG_RESERVED
            wait_count = len(tv.waitlist) + (1 if tv.has_reservation(now) else 0)
            fresh = flags & TV_FLAG_IN_FIGHT and now - tv.score_at <= TV_SCORE_SECONDS
            row = TV_ROW_BODY.pack(
                session.kid, session.key, session.host.xuid, self.padded(session.host.gamertag, 16),
                self.ina_bytes(session.host.ina), *session.slots, flags,
                len(tv.spectators), TV_MAX_SPECTATORS, min(255, wait_count),
                self.padded(self._fighter_tag(session, tv.fighter0_xuid), 16),
                self.padded(self._fighter_tag(session, tv.fighter1_xuid), 16),
                len(attributes),
            ) + attributes + (tv.score if fresh else b"")
            answers.append((self.header(TV_ROW) + nonce +
                            TV_ROW_HEAD.pack(req, self.HRESULT_OK, index, len(rows)) + row, sender))
        return answers

    def handle_watch(self, body, nonce, sender, now):
        req, kid, action = TV_WATCH_BODY.unpack(body)
        me = self.mm.online_at(sender, now)

        def status(hresult, session=None, extra_flags=0):
            if session is None:
                return [(self.header(TV_STATUS) + nonce +
                         TV_STATUS_BODY.pack(req, hresult, kid, 0, TV_MAX_SPECTATORS, 0, 0, extra_flags), sender)]
            tv = session.tv
            flags = (tv.flags & TV_FLAG_IN_FIGHT) | extra_flags
            return [(self.header(TV_STATUS) + nonce + TV_STATUS_BODY.pack(
                req, hresult, session.kid, len(tv.spectators), TV_MAX_SPECTATORS,
                tv.waitlist_pos(me.xuid), tv.offer_seconds(me.xuid, now), flags
            ), sender)]

        if me is None:
            return status(self.E_ACCESSDENIED)
        if action == TV_ACTION_LEAVE:
            return status(self.HRESULT_OK) + self.unwatch(me.xuid, now)
        session = self.mm.sessions.get(kid)
        if session is None or not session.public_session or session.digest != me.digest:
            return status(self.E_INVALIDARG, None, TV_STATUS_CLOSED)
        tv = session.tv
        if action == TV_ACTION_WATCH:
            if me.xuid in session.members or session.host is me:
                return status(self.E_INVALIDARG)
            if me.xuid not in tv.spectators:
                pushes = self.unwatch(me.xuid, now)
                if (len(tv.spectators) >= TV_MAX_SPECTATORS or
                        len(self.watching) >= TV_MAX_SPECTATORS_GLOBAL or
                        len(self.by_address.get(sender[0], ())) >= TV_SPECTATORS_PER_ADDRESS):
                    return status(self.E_FAIL, session) + pushes
                tv.spectators[me.xuid] = True
                self.watching[me.xuid] = (session.kid, sender[0])
                self.by_address.setdefault(sender[0], set()).add(me.xuid)
                me.spectating_kid = session.kid
            else:
                pushes = []
                tv.spectators[me.xuid] = True
            out = status(self.HRESULT_OK, session) + pushes
            out.append(self.state_packet(session, me, now))
            if (tv.flags & TV_FLAG_IN_FIGHT) and tv.header:
                out.append((self.header(TV_FRAME) + me.nonce +
                            TV_FRAME_HEAD.pack(session.kid, TV_STREAM_HEADER, 0, len(tv.header)) +
                            tv.header, me.endpoint))
            out.extend(self.notify_lobby_viewers(session, now))
            return out
        if me.xuid not in tv.spectators:
            return status(self.E_INVALIDARG, session)
        if action == TV_ACTION_WAITLIST_JOIN:
            if tv.reserved_xuid != me.xuid and me.xuid not in tv.waitlist:
                tv.waitlist.append(me.xuid)
            return status(self.HRESULT_OK, session) + self.advance_waitlist(session, now)
        if action == TV_ACTION_WAITLIST_LEAVE:
            if me.xuid in tv.waitlist:
                tv.waitlist.remove(me.xuid)
            pushes = []
            if tv.reserved_xuid == me.xuid:
                tv.clear_reservation()
                pushes.extend(self.advance_waitlist(session, now))
            return status(self.HRESULT_OK, session) + pushes
        if action == TV_ACTION_WAITLIST_ACCEPT:
            if tv.reserved_xuid != me.xuid or tv.reserved_until <= now:
                return status(self.E_INVALIDARG, session)
            tv.reserved_accepted = True
            tv.reserved_until = now + TV_ACCEPT_SECONDS
            return status(self.HRESULT_OK, session)
        return status(self.E_INVALIDARG, session)

    def handle_lobby_state(self, body, sender, now):
        _req, kid, flags, f0, f1, settings_len, count = TV_LOBBY_STATE_HEAD.unpack_from(body)
        me = self.mm.online_at(sender, now)
        session = self.mm.sessions.get(kid)
        if me is None or session is None or session.host is not me or not session.public_session:
            return []
        offset = TV_LOBBY_STATE_HEAD.size
        settings = bytes(body[offset:offset + settings_len])
        offset += settings_len
        players = []
        for _ in range(count):
            players.append(TV_PLAYER_ENTRY.unpack_from(body, offset))
            offset += TV_PLAYER_ENTRY.size
        tv = session.tv
        was_fighting = bool(tv.flags & TV_FLAG_IN_FIGHT)
        now_fighting = bool(flags & TV_FLAG_IN_FIGHT)
        tv.flags = TV_FLAG_IN_FIGHT if now_fighting else 0
        tv.fighter0_xuid, tv.fighter1_xuid = f0, f1
        tv.settings = settings
        tv.players = tuple(players)
        if not now_fighting:
            tv.header = None
            tv.score = b""
        out = []
        for xuid in list(tv.spectators):
            viewer = self.mm.accounts.get(xuid)
            if viewer is not None and self.online(viewer, now):
                out.append(self.state_packet(session, viewer, now))
        if was_fighting != now_fighting and tv.spectators:
            out.extend(self.notify_lobby_viewers(session, now))
        return out

    def handle_score(self, body, sender, now):
        _req, kid = TV_SCORE_BODY.unpack_from(body)
        me = self.mm.online_at(sender, now)
        session = self.mm.sessions.get(kid)
        if me is None or session is None or session.host is not me or not session.public_session:
            return []
        session.tv.score = bytes(body[TV_SCORE_BODY.size:])
        session.tv.score_at = now
        return []

    def handle_publish(self, nonce, cookie, body, data, sender, now):
        if len(body) < TV_PUBLISH_HEAD.size or len(data) > self.ASKED + TV_PUBLISH_HEAD.size + TV_MAX_PAYLOAD:
            return []
        kid, stream_kind, payload_len = TV_PUBLISH_HEAD.unpack_from(body)
        if (stream_kind not in (TV_STREAM_HEADER, TV_STREAM_FRAME, TV_STREAM_END) or
                payload_len > TV_MAX_PAYLOAD or TV_PUBLISH_HEAD.size + payload_len != len(body)):
            return []
        refresh, refused = self.mm.check_cookie(sender, cookie, nonce, now, self.mm.by_endpoint.get(sender))
        if refused is not None:
            return refused
        me = self.mm.online_at(sender, now)
        session = self.mm.sessions.get(kid)
        if (me is None or session is None or not session.public_session or not session.tv.spectators or
                (me.xuid != session.host.xuid and me.xuid not in session.members)):
            return refresh
        tv = session.tv
        cur = tv.publisher_xuid
        if cur is not None and cur != me.xuid:
            cur_acc = self.mm.accounts.get(cur)
            cur_alive = cur_acc is not None and self.online(cur_acc, now) and (now - tv.publisher_seen <= TV_PUBLISHER_SILENT)
            if cur_alive and me.xuid != tv.fighter0_xuid:
                return refresh
        tv.publisher_xuid = me.xuid
        tv.publisher_seen = now
        if tv.publish_tick(now) > TV_PUBLISH_PER_SECOND:
            self.mm.over_cap += 1
            return refresh
        payload = body[TV_PUBLISH_HEAD.size:]
        if stream_kind == TV_STREAM_HEADER:
            tv.header = bytes(payload)
        elif stream_kind == TV_STREAM_END:
            tv.header = None
        out = []
        for xuid, needs_first in list(tv.spectators.items()):
            viewer = self.mm.accounts.get(xuid)
            if viewer is None or not self.online(viewer, now):
                continue
            fflags = 0
            if stream_kind == TV_STREAM_FRAME and needs_first:
                fflags = TV_FRAME_FIRST
                tv.spectators[xuid] = False
            packet = (self.header(TV_FRAME) + viewer.nonce +
                      TV_FRAME_HEAD.pack(kid, stream_kind, fflags, payload_len) + payload)
            out.append((packet, viewer.endpoint))
            self.mm.relayed += 1
            self.mm.relayed_bytes += len(packet)
        return out + refresh
