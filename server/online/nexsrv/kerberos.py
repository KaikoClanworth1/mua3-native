"""NEX's Kerberos-style login tickets: RC4 with an HMAC-MD5 appended.

The ticket the client gets is encrypted with a key we hand it at login (the Switch's "source key"); inside is the
session key and an inner ticket only this server reads, which the client gives back when it connects to the secure
port. The inner ticket's form is ours (the client treats it as opaque).
"""
import hashlib
import hmac
import os
import struct
import time

SESSION_KEY_SIZE = 32
TICKET_LIFETIME = 120          # seconds between login and the secure connection
RENDEZVOUS_PID = 257049437023956657   # the secure server's account on the Switch


def rc4(key, data):
    s = list(range(256))
    j = 0
    for i in range(256):
        j = (j + s[i] + key[i % len(key)]) & 0xFF
        s[i], s[j] = s[j], s[i]
    out = bytearray(len(data))
    i = j = 0
    for n, b in enumerate(data):
        i = (i + 1) & 0xFF
        j = (j + s[i]) & 0xFF
        s[i], s[j] = s[j], s[i]
        out[n] = b ^ s[(s[i] + s[j]) & 0xFF]
    return bytes(out)


def encrypt(key, plain):
    c = rc4(key, plain)
    return c + hmac.new(key, c, hashlib.md5).digest()


def decrypt(key, blob):
    """The plain bytes, or None when the check fails."""
    if len(blob) < 16:
        return None
    c, mac = blob[:-16], blob[-16:]
    if not hmac.compare_digest(hmac.new(key, c, hashlib.md5).digest(), mac):
        return None
    return rc4(key, c)


class TicketMaker:
    def __init__(self):
        self.server_key = os.urandom(32)

    def make(self, pid):
        """(ticket for the client, source key as hex text)."""
        session_key = os.urandom(SESSION_KEY_SIZE)
        source_key = os.urandom(16)
        info = struct.pack("<QQ", int(time.time()), pid) + session_key
        nonce = os.urandom(16)
        inner = nonce + encrypt(hashlib.md5(self.server_key + nonce).digest(), info)
        outer = session_key + struct.pack("<QI", RENDEZVOUS_PID, len(inner)) + inner
        return encrypt(source_key, outer), source_key.hex()

    def open(self, inner):
        """(pid, session key) from an inner ticket of ours that is still fresh, or None."""
        if len(inner) != 16 + 16 + SESSION_KEY_SIZE + 16:
            return None
        info = decrypt(hashlib.md5(self.server_key + inner[:16]).digest(), inner[16:])
        if info is None:
            return None
        issued, pid = struct.unpack_from("<QQ", info)
        if not 0 <= time.time() - issued <= TICKET_LIFETIME:
            return None
        return pid, info[16:]
