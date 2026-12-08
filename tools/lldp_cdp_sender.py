#!/usr/bin/env python3
"""
Envia trames LLDP i/o CDP de prova per una interfície Ethernet, fent de
"switch" fals per provar el monitor LLDP/CDP sense equipament de xarxa.

Muntatge: cable de xarxa DIRECTE entre una interfície lliure del PC i l'ESP32.

  ⚠ No l'executeu en una interfície connectada a una xarxa real (feina,
    casa...): injectar LLDP/CDP falsos pot confondre els equips de xarxa.
    Per seguretat, l'script es nega a enviar per una interfície que tingui
    una IPv4 que no sigui 169.254.x.x, si no s'hi afegeix --force.

Requisits: Windows + Npcap (o Linux/macOS amb libpcap). Sense dependències
de Python externes. Pot caldre executar-lo com a administrador si Npcap es
va instal·lar en mode "només administradors".

Exemples:
  python tools/lldp_cdp_sender.py --list
  python tools/lldp_cdp_sender.py --iface I219
  python tools/lldp_cdp_sender.py --iface I219 --proto cdp --name SW-CORE-01 --port GigabitEthernet1/0/24 --vlan 120
  python tools/lldp_cdp_sender.py --iface I219 --proto both --interval 5
  python tools/lldp_cdp_sender.py --iface I219 --lldp-vlan name   (VLAN només com a "VLAN Name", subtipus 3)
  python tools/lldp_cdp_sender.py --pcap prova.pcap                (no envia: desa les trames per obrir-les amb Wireshark)
  python tools/lldp_cdp_sender.py --iface I219 --proto both --dhcp  (a més, fa de servidor DHCP i d'"internet" FALSOS)

Mode --dhcp (NOMÉS per veure la pantalla completa, amb cable directe):
  - Respon DHCP DISCOVER/REQUEST: IP 192.168.77.100, GW 192.168.77.1,
    DNS 192.168.77.1 i 8.8.8.8 (configurable amb --dhcp-*).
  - Respon ARP del gateway i qualsevol ping (ICMP echo), de manera que
    el test d'internet de l'ESP32 (ping a 8.8.8.8) surt com a OK.
  - Respon qualsevol consulta DNS (tipus A) amb 192.0.2.1, perquè el test
    DNS de l'ESP32 (google.com) també surti com a OK.
  ⚠ Un servidor DHCP fals en una xarxa real deixaria sense servei la resta
    d'equips. La protecció de --force s'aplica igualment.
"""
import argparse
import ctypes
import ctypes.util
import os
import struct
import sys
import time

# ═══════════════════════════════════════════════════════════════
# Construcció de trames
# ═══════════════════════════════════════════════════════════════
LLDP_MCAST = bytes.fromhex("0180c200000e")
CDP_MCAST = bytes.fromhex("01000ccccccc")


def mac_bytes(s):
    b = bytes.fromhex(s.replace(":", "").replace("-", ""))
    if len(b) != 6:
        raise ValueError(f"MAC no vàlida: {s}")
    return b


def pad60(frame):
    return frame + bytes(max(0, 60 - len(frame)))


def lldp_tlv(t, value):
    if len(value) > 511:
        raise ValueError("TLV LLDP massa llarg")
    return struct.pack(">H", (t << 9) | len(value)) + value


def build_lldp(src, a):
    t = [
        lldp_tlv(1, b"\x04" + src),                          # Chassis ID, subtype 4 = MAC
        lldp_tlv(2, b"\x05" + a.port.encode()),              # Port ID, subtype 5 = nom d'interfície
        lldp_tlv(3, struct.pack(">H", a.ttl)),               # TTL
    ]
    if a.desc:
        t.append(lldp_tlv(4, a.desc.encode()))               # Port Description
    if a.name:
        t.append(lldp_tlv(5, a.name.encode()))               # System Name
    t.append(lldp_tlv(6, a.sysdesc.encode()))                # System Description
    t.append(lldp_tlv(7, struct.pack(">HH", 0x0014, 0x0004)))  # Capabilities: bridge+router / bridge
    oui_8021 = b"\x00\x80\xc2"
    if a.vlan and a.lldp_vlan in ("pvid", "both"):
        # IEEE 802.1 subtype 1 = Port VLAN ID (PVID)
        t.append(lldp_tlv(127, oui_8021 + b"\x01" + struct.pack(">H", a.vlan)))
    if a.vlan and a.lldp_vlan in ("name", "both"):
        # IEEE 802.1 subtype 3 = VLAN Name: VID(2) + len(1) + nom
        vname = f"VLAN{a.vlan:04d}".encode()
        t.append(lldp_tlv(127, oui_8021 + b"\x03" + struct.pack(">HB", a.vlan, len(vname)) + vname))
    t.append(lldp_tlv(0, b""))                               # End of LLDPDU
    return pad60(LLDP_MCAST + src + b"\x88\xcc" + b"".join(t))


def inet_checksum(data):
    if len(data) % 2:
        data += b"\x00"
    s = sum(struct.unpack(f">{len(data) // 2}H", data))
    while s >> 16:
        s = (s & 0xFFFF) + (s >> 16)
    return (~s) & 0xFFFF


def cdp_checksum(data):
    # Checksum d'Internet amb la peculiaritat de Cisco per a longituds senars:
    # l'últim byte va a la part BAIXA de l'última paraula (0x00XX), no a l'alta.
    # Si l'últim byte és >= 0x80 es tracta com a signat (0xFFXX).
    if len(data) % 2:
        last = data[-1]
        data = data[:-1] + (b"\xff" if last & 0x80 else b"\x00") + bytes([last])
    s = sum(struct.unpack(f">{len(data) // 2}H", data))
    while s >> 16:
        s = (s & 0xFFFF) + (s >> 16)
    return (~s) & 0xFFFF


def cdp_tlv(t, value):
    return struct.pack(">HH", t, 4 + len(value)) + value


def build_cdp(src, a):
    t = [
        cdp_tlv(0x0001, a.name.encode()),                    # Device ID
        cdp_tlv(0x0003, a.port.encode()),                    # Port ID
        cdp_tlv(0x0004, struct.pack(">I", 0x00000028)),      # Capabilities: Switch + IGMP
        cdp_tlv(0x0005, a.sysdesc.encode()),                 # Software Version
        cdp_tlv(0x0006, a.platform.encode()),                # Platform
    ]
    if a.vlan:
        t.append(cdp_tlv(0x000A, struct.pack(">H", a.vlan)))  # Native VLAN
    t.append(cdp_tlv(0x000B, b"\x01"))                       # Duplex: full
    body = b"".join(t)
    hdr = struct.pack(">BBH", 2, min(a.ttl, 255), 0)         # versió 2, TTL, checksum=0
    cks = cdp_checksum(hdr + body)
    pdu = struct.pack(">BBH", 2, min(a.ttl, 255), cks) + body
    llc_snap = b"\xaa\xaa\x03" + b"\x00\x00\x0c" + b"\x20\x00"
    payload = llc_snap + pdu
    return pad60(CDP_MCAST + src + struct.pack(">H", len(payload)) + payload)


# ═══════════════════════════════════════════════════════════════
# DHCP / ARP / ICMP falsos (mode --dhcp)
# ═══════════════════════════════════════════════════════════════
BCAST = b"\xff" * 6


def ip_b(s):
    return bytes(int(x) for x in s.split("."))


def ip_s(b):
    return ".".join(str(x) for x in b)


def mac_s(b):
    return ":".join(f"{x:02x}" for x in b)


def ip_header(src, dst, proto, payload_len, ident=0):
    h = struct.pack(">BBHHHBBH4s4s", 0x45, 0, 20 + payload_len, ident, 0, 64, proto, 0, src, dst)
    return h[:10] + struct.pack(">H", inet_checksum(h)) + h[12:]


def udp_packet(src_ip, dst_ip, sport, dport, data):
    ln = 8 + len(data)
    pseudo = src_ip + dst_ip + struct.pack(">BBH", 0, 17, ln)
    cks = inet_checksum(pseudo + struct.pack(">HHHH", sport, dport, ln, 0) + data) or 0xFFFF
    return struct.pack(">HHHH", sport, dport, ln, cks) + data


def dhcp_options(raw):
    opts, i = {}, 0
    while i < len(raw):
        t = raw[i]
        if t == 255:
            break
        if t == 0:
            i += 1
            continue
        if i + 1 >= len(raw):
            break
        ln = raw[i + 1]
        opts[t] = raw[i + 2:i + 2 + ln]
        i += 2 + ln
    return opts


def local_macs():
    """MAC de tots els adaptadors d'aquest PC (per no respondre-li mai)."""
    macs = set()
    try:
        if os.name == "nt":
            import subprocess
            out = subprocess.run(["getmac", "/FO", "CSV", "/NH"], capture_output=True, text=True,
                                 errors="replace", timeout=10).stdout
            for line in out.splitlines():
                m = line.split(",")[0].strip().strip('"')
                if len(m) == 17:
                    macs.add(mac_bytes(m))
        else:
            for n in os.listdir("/sys/class/net"):
                with open(f"/sys/class/net/{n}/address") as f:
                    m = f.read().strip()
                if len(m) == 17:
                    macs.add(mac_bytes(m))
    except Exception as e:                              # no és crític
        print(f"  (avís: no he pogut llegir les MAC locals: {e})")
    return macs


class FakeNet:
    """Servidor DHCP + gateway + 'internet' falsos per a un sol segment directe."""

    def __init__(self, a, src_mac):
        self.mac = src_mac
        self.server = ip_b(a.dhcp_server)
        self.gw = ip_b(a.dhcp_gw or a.dhcp_server)
        self.mask = ip_b(a.dhcp_mask)
        self.dns = [ip_b(x) for x in a.dhcp_dns.split(",") if x]
        self.first = ip_b(a.dhcp_ip)
        self.lease = a.dhcp_lease
        self.leases = {}              # MAC client -> IP
        self.ident = 1
        self.ignore = local_macs()    # mai responem al mateix PC

    def ip_for(self, mac):
        if mac not in self.leases:
            last = self.first[3] + len(self.leases)
            self.leases[mac] = self.first[:3] + bytes([min(last, 254)])
        return self.leases[mac]

    def eth_ip(self, dst_mac, ip_pkt):
        return pad60(dst_mac + self.mac + b"\x08\x00" + ip_pkt)

    def handle(self, fr):
        """Retorna (trames de resposta, missatge) per a la trama rebuda."""
        if len(fr) < 42 or fr[6:12] in self.ignore or fr[6:12] == self.mac:
            return [], None
        etype = struct.unpack(">H", fr[12:14])[0]
        if etype == 0x0806:
            return self._arp(fr)
        if etype != 0x0800 or fr[14] >> 4 != 4:
            return [], None
        ihl = (fr[14] & 0x0F) * 4
        ip = fr[14:]
        proto, src, dst = ip[9], ip[12:16], ip[16:20]
        l4 = ip[ihl:struct.unpack(">H", ip[2:4])[0]]
        if proto == 17 and len(l4) >= 8 and struct.unpack(">H", l4[2:4])[0] == 67:
            return self._dhcp(l4[8:])
        if proto == 17 and len(l4) >= 8 and struct.unpack(">H", l4[2:4])[0] == 53:
            return self._dns(fr[6:12], src, dst, struct.unpack(">H", l4[0:2])[0], l4[8:])
        if proto == 1 and len(l4) >= 8 and l4[0] == 8:      # ICMP echo request
            return self._icmp(fr[6:12], src, dst, l4)
        return [], None

    def _arp(self, fr):
        a = fr[14:42]
        op, sha, spa, tpa = struct.unpack(">H", a[6:8])[0], a[8:14], a[14:18], a[24:28]
        if op != 1 or tpa != self.gw or spa == b"\x00" * 4:    # no responem als probes del DHCP
            return [], None
        rep = struct.pack(">HHBBH", 1, 0x0800, 6, 4, 2) + self.mac + self.gw + sha + spa
        return [pad60(sha + self.mac + b"\x08\x06" + rep)], f"ARP {ip_s(self.gw)} és a {mac_s(self.mac)}"

    def _icmp(self, cmac, src, dst, l4):
        body = b"\x00\x00\x00\x00" + l4[4:]
        body = body[:2] + struct.pack(">H", inet_checksum(body)) + body[4:]
        self.ident += 1
        pkt = ip_header(dst, src, 1, len(body), self.ident) + body
        return [self.eth_ip(cmac, pkt)], f"PING {ip_s(src)} -> {ip_s(dst)} respost"

    def _dns(self, cmac, src, dst, sport, q):
        """Respon qualsevol consulta A amb 192.0.2.1 (adreça de documentació)."""
        if len(q) < 17 or q[2] & 0x80:                       # no és una consulta
            return [], None
        i, labels = 12, []
        while i < len(q) and q[i] != 0:                      # QNAME
            labels.append(q[i + 1:i + 1 + q[i]].decode(errors="replace"))
            i += 1 + q[i]
        end = i + 5                                          # 0 + QTYPE + QCLASS
        if end > len(q):
            return [], None
        qtype = struct.unpack(">H", q[i + 1:i + 3])[0]
        question = q[12:end]
        an = 1 if qtype == 1 else 0
        resp = q[0:2] + bytes.fromhex("8180") + struct.pack(">HHHH", 1, an, 0, 0) + question
        if an:
            resp += bytes.fromhex("c00c") + struct.pack(">HHIH", 1, 1, 60, 4) + bytes([192, 0, 2, 1])
        self.ident += 1
        pkt = ip_header(dst, src, 17, 8 + len(resp), self.ident) + udp_packet(dst, src, 53, sport, resp)
        return [self.eth_ip(cmac, pkt)], f"DNS {'.'.join(labels)} ({ip_s(dst)}) -> 192.0.2.1"

    def _dhcp(self, b):
        if len(b) < 240 or b[0] != 1 or b[236:240] != b"\x63\x82\x53\x63":
            return [], None
        xid, flags, chaddr = b[4:8], b[10:12], b[28:34]
        o = dhcp_options(b[240:])
        mtype = o.get(53, b"\x00")[0]
        offer = self.ip_for(chaddr)
        if mtype == 1:                                       # DISCOVER
            rtype, txt = 2, "OFFER"
        elif mtype == 3:                                     # REQUEST
            if 54 in o and o[54] != self.server:
                return [], None                              # ha triat un altre servidor
            want = o.get(50) or b[12:16]
            rtype, txt = (5, "ACK") if want == offer else (6, "NAK")
        else:
            return [], None
        opts = bytes([53, 1, rtype, 54, 4]) + self.server
        if rtype != 6:
            opts += bytes([51, 4]) + struct.pack(">I", self.lease)
            opts += bytes([1, 4]) + self.mask + bytes([3, 4]) + self.gw
            if self.dns:
                opts += bytes([6, 4 * len(self.dns)]) + b"".join(self.dns)
        opts += b"\xff"
        bootp = (struct.pack(">BBBB", 2, 1, 6, 0) + xid + b"\x00\x00" + flags + bytes(4)
                 + (offer if rtype != 6 else bytes(4)) + self.server + bytes(4)
                 + chaddr + bytes(10) + bytes(64) + bytes(128) + b"\x63\x82\x53\x63" + opts)
        bcast_ip = b"\xff" * 4
        self.ident += 1
        pkt = ip_header(self.server, bcast_ip, 17, 8 + len(bootp), self.ident) + \
            udp_packet(self.server, bcast_ip, 67, 68, bootp)
        name = {1: "DISCOVER", 3: "REQUEST"}[mtype]
        return [self.eth_ip(BCAST, pkt)], f"DHCP {name} de {mac_s(chaddr)} -> {txt} {ip_s(offer)}"


# ═══════════════════════════════════════════════════════════════
# pcap (Npcap / libpcap) via ctypes
# ═══════════════════════════════════════════════════════════════
class sockaddr(ctypes.Structure):
    _fields_ = [("sa_family", ctypes.c_ushort), ("sa_data", ctypes.c_ubyte * 14)]


class pcap_addr(ctypes.Structure):
    pass


pcap_addr._fields_ = [
    ("next", ctypes.POINTER(pcap_addr)),
    ("addr", ctypes.POINTER(sockaddr)),
    ("netmask", ctypes.POINTER(sockaddr)),
    ("broadaddr", ctypes.POINTER(sockaddr)),
    ("dstaddr", ctypes.POINTER(sockaddr)),
]


class pcap_if(ctypes.Structure):
    pass


pcap_if._fields_ = [
    ("next", ctypes.POINTER(pcap_if)),
    ("name", ctypes.c_char_p),
    ("description", ctypes.c_char_p),
    ("addresses", ctypes.POINTER(pcap_addr)),
    ("flags", ctypes.c_uint),
]


def load_pcap():
    if os.name == "nt":
        npcap = os.path.join(os.environ.get("SystemRoot", r"C:\Windows"), "System32", "Npcap")
        if os.path.isdir(npcap):
            os.add_dll_directory(npcap)
        try:
            return ctypes.CDLL("wpcap.dll")
        except OSError:
            sys.exit("No trobo wpcap.dll. Instal·leu Npcap (https://npcap.com).")
    name = ctypes.util.find_library("pcap")
    if not name:
        sys.exit("No trobo libpcap.")
    return ctypes.CDLL(name)


def list_devices(lib):
    lib.pcap_findalldevs.argtypes = [ctypes.POINTER(ctypes.POINTER(pcap_if)), ctypes.c_char_p]
    errbuf = ctypes.create_string_buffer(256)
    alldevs = ctypes.POINTER(pcap_if)()
    if lib.pcap_findalldevs(ctypes.byref(alldevs), errbuf) != 0:
        sys.exit(f"pcap_findalldevs: {errbuf.value.decode(errors='replace')}")
    devs = []
    d = alldevs
    while d:
        ipv4 = []
        a = d.contents.addresses
        while a:
            sa = a.contents.addr
            if sa and sa.contents.sa_family == 2:           # AF_INET
                ipv4.append(".".join(str(x) for x in sa.contents.sa_data[2:6]))
            a = a.contents.next
        devs.append({
            "name": d.contents.name.decode(errors="replace"),
            "desc": (d.contents.description or b"").decode(errors="replace"),
            "ipv4": ipv4,
        })
        d = d.contents.next
    lib.pcap_freealldevs(alldevs)
    return devs


class timeval(ctypes.Structure):
    _fields_ = [("tv_sec", ctypes.c_long), ("tv_usec", ctypes.c_long)]


class pcap_pkthdr(ctypes.Structure):
    _fields_ = [("ts", timeval), ("caplen", ctypes.c_uint32), ("len", ctypes.c_uint32)]


def next_frame(lib, h):
    """Trama rebuda (bytes) o None si ha passat el timeout de lectura."""
    hdr = ctypes.POINTER(pcap_pkthdr)()
    data = ctypes.POINTER(ctypes.c_ubyte)()
    if lib.pcap_next_ex(h, ctypes.byref(hdr), ctypes.byref(data)) != 1:
        return None
    return ctypes.string_at(data, hdr.contents.caplen)


def open_device(lib, name, promisc=False):
    lib.pcap_open_live.restype = ctypes.c_void_p
    lib.pcap_open_live.argtypes = [ctypes.c_char_p, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_char_p]
    lib.pcap_sendpacket.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_int]
    lib.pcap_geterr.restype = ctypes.c_char_p
    lib.pcap_geterr.argtypes = [ctypes.c_void_p]
    lib.pcap_close.argtypes = [ctypes.c_void_p]
    lib.pcap_next_ex.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.POINTER(pcap_pkthdr)),
                                 ctypes.POINTER(ctypes.POINTER(ctypes.c_ubyte))]
    errbuf = ctypes.create_string_buffer(256)
    h = lib.pcap_open_live(name.encode(), 65535, 1 if promisc else 0, 100, errbuf)
    if not h:
        sys.exit(f"No puc obrir la interfície: {errbuf.value.decode(errors='replace')}")
    return h


def write_pcap(path, frames):
    with open(path, "wb") as f:
        f.write(struct.pack("<IHHiIII", 0xA1B2C3D4, 2, 4, 0, 0, 65535, 1))
        now = time.time()
        for i, fr in enumerate(frames):
            ts = now + i
            f.write(struct.pack("<IIII", int(ts), int((ts % 1) * 1e6), len(fr), len(fr)))
            f.write(fr)


# ═══════════════════════════════════════════════════════════════
def main():
    p = argparse.ArgumentParser(description="Envia trames LLDP/CDP de prova (fa de switch fals).",
                                formatter_class=argparse.RawDescriptionHelpFormatter, epilog=__doc__)
    p.add_argument("--list", action="store_true", help="llista les interfícies i surt")
    p.add_argument("--iface", help="interfície: part de la descripció (p. ex. I219) o nom Npcap complet")
    p.add_argument("--proto", choices=["lldp", "cdp", "both", "none"], default="lldp",
                   help="protocol a enviar (both = alterna LLDP i CDP; none = cap, p. ex. només --dhcp)")
    p.add_argument("--name", default="SW-PROVA-01", help="nom del switch (System Name / Device ID)")
    p.add_argument("--port", default="GigabitEthernet1/0/24", help="port (Port ID)")
    p.add_argument("--desc", default="Roseta 2.14 - Despatx", help="descripció del port (LLDP)")
    p.add_argument("--platform", default="cisco WS-C2960X-48FPD-L", help="plataforma (CDP; es mostra com a descripció)")
    p.add_argument("--sysdesc", default="Switch de proves (lldp_cdp_sender.py)", help="descripció del sistema")
    p.add_argument("--vlan", type=int, default=120, help="VLAN (0 = no enviar)")
    p.add_argument("--lldp-vlan", choices=["pvid", "name", "both"], default="both",
                   help="com s'envia la VLAN per LLDP: pvid (subtipus 1), name (subtipus 3) o tots dos")
    p.add_argument("--ttl", type=int, default=120, help="TTL en segons")
    p.add_argument("--interval", type=float, default=3.0, help="segons entre trames")
    p.add_argument("--count", type=int, default=0, help="nombre de trames (0 = infinit, Ctrl+C per aturar)")
    p.add_argument("--src-mac", default="02:00:5e:10:00:01", help="MAC origen (per defecte, una d'administració local)")
    p.add_argument("--pcap", help="no envia: desa les trames en aquest fitxer .pcap i surt")
    p.add_argument("--force", action="store_true", help="permet enviar per una interfície amb IPv4 real")
    p.add_argument("--dhcp", action="store_true", help="fa de servidor DHCP, gateway i 'internet' FALSOS")
    p.add_argument("--dhcp-ip", default="192.168.77.100", help="IP que s'assigna (mode --dhcp)")
    p.add_argument("--dhcp-server", default="192.168.77.1", help="IP del servidor DHCP fals")
    p.add_argument("--dhcp-gw", default="", help="gateway (per defecte, el servidor)")
    p.add_argument("--dhcp-mask", default="255.255.255.0", help="màscara")
    p.add_argument("--dhcp-dns", default="192.168.77.1,8.8.8.8", help="DNS separats per comes")
    p.add_argument("--dhcp-lease", type=int, default=3600, help="durada de la concessió (s)")
    a = p.parse_args()

    if not 0 <= a.vlan <= 4094:
        p.error("--vlan ha d'estar entre 0 i 4094")
    src = mac_bytes(a.src_mac)
    builders = {"lldp": [build_lldp], "cdp": [build_cdp], "both": [build_lldp, build_cdp], "none": []}[a.proto]
    if not builders and not a.dhcp:
        p.error("amb --proto none cal --dhcp")

    if a.pcap:
        write_pcap(a.pcap, [b(src, a) for b in builders])
        print(f"Desades {len(builders)} trames a {a.pcap}")
        return

    lib = load_pcap()
    devs = list_devices(lib)

    if a.list or not a.iface:
        print("Interfícies disponibles:")
        for d in devs:
            ip = ", ".join(d["ipv4"]) or "-"
            print(f"  {d['desc'] or '(sense descripció)'}\n      nom: {d['name']}\n      IPv4: {ip}")
        if not a.iface:
            print("\nIndiqueu la interfície amb --iface (p. ex. --iface I219).")
        return

    match = [d for d in devs if a.iface == d["name"] or a.iface.lower() in d["desc"].lower()]
    if len(match) != 1:
        sys.exit(f"--iface '{a.iface}' coincideix amb {len(match)} interfícies. Feu servir --list i sigueu més concrets.")
    dev = match[0]

    real_ip = [ip for ip in dev["ipv4"] if not ip.startswith("169.254.") and ip != "0.0.0.0"]
    if real_ip and not a.force:
        sys.exit(f"ATUREM: la interfície '{dev['desc']}' té IPv4 {', '.join(real_ip)}; sembla connectada a una xarxa real.\n"
                 "Connecteu-hi només l'ESP32 amb un cable directe, o afegiu --force si n'esteu segurs.")

    # Amb --dhcp cal mode promiscu: els pings de l'ESP32 van a la MAC falsa del gateway
    h = open_device(lib, dev["name"], promisc=a.dhcp)
    fake = FakeNet(a, src) if a.dhcp else None
    if builders:
        print(f"Enviant {a.proto.upper()} per '{dev['desc']}' cada {a.interval:g} s  (Ctrl+C per aturar)")
        print(f"  switch={a.name}  port={a.port}  desc={a.desc if a.proto != 'cdp' else a.platform}  vlan={a.vlan or '-'}")
    if fake:
        print(f"DHCP FALS actiu: IP {a.dhcp_ip}  GW {ip_s(fake.gw)}  DNS {a.dhcp_dns}  (+ respostes ARP/ping/DNS)")
        print(f"  s'ignoren les {len(fake.ignore)} MAC d'aquest PC")

    def send(fr, label):
        if lib.pcap_sendpacket(h, fr, len(fr)) != 0:
            print(f"  error enviant: {lib.pcap_geterr(h).decode(errors='replace')}")
            return False
        print(f"  [{time.strftime('%H:%M:%S')}] {label}")
        return True

    n, k, next_tx = 0, 0, time.monotonic()
    try:
        while True:
            if builders and time.monotonic() >= next_tx:
                if a.count and n >= a.count:
                    break
                b = builders[k % len(builders)]
                fr = b(src, a)
                send(fr, f"{b.__name__[6:].upper()} enviat ({len(fr)} bytes)")
                n, k, next_tx = n + 1, k + 1, next_tx + a.interval
            if fake:
                fr = next_frame(lib, h)                     # espera fins a 100 ms
                if fr:
                    replies, msg = fake.handle(fr)
                    for r in replies:
                        send(r, msg)
            else:
                time.sleep(max(0.0, min(0.1, next_tx - time.monotonic())))
    except KeyboardInterrupt:
        print("\nAturat.")
    finally:
        lib.pcap_close(h)


if __name__ == "__main__":
    main()
