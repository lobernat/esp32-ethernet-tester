# ESP32 Ethernet Tester — LLDP / CDP

Comprovador de preses de xarxa (rosetes) basat en un ESP32 amb pantalla
de 1,14". Es connecta a una presa Ethernet i mostra en pocs segons:

- **A quin switch i port** va la presa, i la descripció del port i la VLAN,
  llegint les trames **LLDP** o **CDP** que envia el switch.
- **La configuració IP** que dona el **DHCP**: adreça, porta d'enllaç i DNS.
- **Si hi ha DNS**: resol `google.com` i en mostra el temps de resposta.
- **Si hi ha Internet**: fa ping a `8.8.8.8` i en mostra el temps de resposta.

| Sense cable | Connectat (LLDP) | Connectat (CDP) | Desconnectat |
|:-:|:-:|:-:|:-:|
| <img src="captures_pantalla/no-cable.jpg" width="180" alt="Pantalla sense cable"> | <img src="captures_pantalla/lldp.jpg" width="180" alt="Connectat per LLDP"> | <img src="captures_pantalla/cdp.jpg" width="180" alt="Connectat per CDP"> | <img src="captures_pantalla/desconnectat.jpg" width="180" alt="Cable desconnectat"> |

*Fotos fetes amb el switch fals de [`tools/lldp_cdp_sender.py`](#proves-sense-switch-toolslldp_cdp_senderpy):
totes les dades de xarxa són de prova.*

---

## Maquinari

| Component | Model |
|-----------|-------|
| Placa ESP32 | ideaspark ESP32 amb pantalla ST7789 1,14" (135×240) |
| Mòdul Ethernet | LAN8720 (RMII) |
| Alimentació | Bateria LiPo (opcional; nivell llegit pel GPIO34) |

Carcassa imprimible en 3D (OpenSCAD, paramètrica): vegeu [`carcassa/`](carcassa/).

### Pinout de la pantalla (integrada a la placa)

| LCD | GPIO |
|-----|------|
| MOSI | 23 |
| SCLK | 18 |
| CS | 15 |
| DC | 2 |
| RST | 4 |
| BLK | 32 |

### Pinout LAN8720 → ESP32

> ⚠️ La pantalla fa servir els GPIO18 i GPIO23, que són els pins MDC/MDIO
> per defecte. El codi reassigna MDC al **GPIO14** i MDIO al **GPIO13**.

| Pin LAN8720 | GPIO ESP32 | Funció RMII |
|-------------|-----------|-------------|
| TX1 | 22 | RMII_TXD1 |
| TX0 | 19 | RMII_TXD0 |
| TX-EN | 21 | RMII_TX_EN |
| RX0 | 25 | RMII_RXD0 |
| RX1 | 26 | RMII_RXD1 |
| CRS | 27 | RMII_CRS_DV |
| nINT/RETCLK | **0** | Rellotge de 50 MHz del PHY → ESP32 |
| MDC | **14** | SMI MDC (reassignat) |
| MDIO | **13** | SMI MDIO (reassignat) |
| NRST | — | No el controla el firmware (reset intern del LAN8720) |
| VCC | 3,3 V | |
| GND | GND | |

### Notes de muntatge

- **GPIO0 / RETCLK:** el GPIO0 també és el botó BOOT. Soldeu el fil al pad
  del GPIO0 del botó BOOT (el costat que *no* va a GND).
- **Arrencada:** si el LAN8720 ja emet el rellotge de 50 MHz pel GPIO0
  mentre l'ESP32 arrenca, l'ESP32 pot entrar en mode de programació i no
  arrencar. Si passa, una resistència de 10 kΩ entre NRST i GND manté el PHY
  aturat durant l'arrencada.

---

## Què es mostra a la pantalla

| Pantalla | Quan | Contingut |
|----------|------|-----------|
| **Sense cable** | No hi ha enllaç Ethernet | Animació d'un connector RJ45 i el text "Cable NO detectat" |
| **Connectant** | Hi ha enllaç, però falten dades | Indicadors girant mentre arriben el DHCP i l'LLDP/CDP |
| **Connectat** | S'han rebut totes les dades | Switch, port, descripció, VLAN, IP, porta d'enllaç, DNS i proves |
| **Desconnectat** | S'ha tret el cable | Capçalera vermella "! DESCONNECTAT !" amb les últimes dades rebudes |

Detalls:

- **Capçalera de color segons el protocol:** cian per a **LLDP** i groc
  ataronjat per a **CDP**. En desconnectar, l'etiqueta del protocol manté
  el seu color.
- **Noms i adreces** amb lletra suavitzada (antialiasing). La mida s'adapta
  a la llargada del text. Les MAC es mostren senceres, amb separadors.
- **Descripcions de port llargues:** es desplacen suaument (marquesina).
- **DNS secundari:** si el DHCP en dona un, apareix en gris sota el primari.
- **Proves:** `DNS: OK 12ms` i `Internet: OK 54ms` en verd, `Error` en
  vermell, i `Connectant...` en groc mentre es fan.
- **Canvi de presa:** quan es connecta el cable a una altra presa,
  s'esborren totes les dades anteriors.
- **Bateria:** icona amb el nivell de càrrega.

### Màquina d'estats

```
Arrencada
    │
    ▼
SENSE CABLE ── cable connectat ──► CONNECTANT
    ▲                                   │
    │                      DHCP + LLDP/CDP rebuts
    │                                   ▼
    │◄── cable tret (sense dades) ── CONNECTAT
    │                                   │
    │                       cable tret (amb dades)
    │                                   ▼
    │                             DESCONNECTAT
    │                                   │
    └◄──────── cable connectat ─────────┘ (torna a CONNECTANT)
```

---

## Protocols i camps

| Protocol | Encapsulació | MAC destí | Equips |
|----------|-------------|-----------|---------|
| **LLDP** | EtherType `0x88CC` | `01:80:C2:00:00:0E` | La majoria de switches gestionables; també Windows i Linux |
| **CDP** | LLC/SNAP, PID `0x2000` | `01:00:0C:CC:CC:CC` | Cisco i compatibles |

| Camp a la pantalla | LLDP (TLV) | CDP (TLV) |
|--------------------|------------|-----------|
| Switch | 5 — System Name (si no hi és, 1 — Chassis ID) | `0x0001` Device ID |
| Port | 2 — Port ID | `0x0003` Port ID |
| Descripció | 4 — Port Description | `0x0006` Platform |
| VLAN | 127 — IEEE 802.1 (OUI `00:80:C2`), subtipus 3 | `0x000A` Native VLAN |

Un PC amb Windows i el *Microsoft LLDP Protocol Driver* actiu també envia
LLDP. En aquest cas el monitor mostra el nom de l'equip (Chassis ID) i la
seva MAC (Port ID).

### Proves de xarxa

S'executen en obtenir una IP i després es repeteixen cada **30 segons**.

- **Internet:** 4 pings a `8.8.8.8` (1 per segon, 2 s de temps d'espera
  cadascun). La prova és OK si en respon almenys un, i es mostra el temps
  de resposta.
- **DNS:** consulta del registre A de `google.com` directament al DNS
  primari que ha donat el DHCP, sense passar per la memòria cau. Fa fins
  a 2 intents de 2 s.

En DHCP, el dispositiu s'identifica amb el nom `lldp-monitor`.

---

## Compilació i programació

> **Sense compilar:** a les [Releases](https://github.com/lobernat/esp32-ethernet-tester/releases/latest)
> hi ha el firmware compilat (`esp32-ethernet-tester-merged.bin`), que es pot
> gravar a l'adreça `0x0` des del navegador o amb `esptool`. Les instruccions
> són a la mateixa pàgina.

Per compilar-lo, cal **ESP-IDF v6.0 o superior** (provat amb **v6.1.1**). A Windows es pot
instal·lar amb l'ESP-IDF Installation Manager:

```bash
winget install Espressif.EIM-CLI
eim install -i v6.1.1 -t esp32
```

```bash
idf.py set-target esp32      # només la primera vegada
idf.py build
idf.py -p COM5 -b 115200 flash monitor
```

A 115200 baud la programació és més fiable amb el xip USB CH340 de la placa.
Si canvieu de PC o de versió de l'IDF, feu primer `idf.py fullclean`.

### Dependències

Des de l'ESP-IDF v6, el driver del PHY LAN87xx ja no forma part de l'IDF.
Es declara a `main/idf_component.yml` i el *Component Manager* el baixa a
`managed_components/` en el primer build:

```yaml
dependencies:
  idf: '>=6.0'
  espressif/lan87xx: '^1.1.0'
```

### Sortida pel port sèrie

```
I (...) lldp_lcd: LAN8720 OK (promiscu activat)
I (...) lldp_lcd: Ethernet CONNECTAT → ACQUIRING
I (...) lldp_lcd: IP:192.168.77.100 GW:192.168.77.1 DNS1:192.168.77.1 DNS2:8.8.8.8
I (...) lldp_lcd: CDP -> Device:SW-PROVA-01 Port:GigabitEthernet1/0/24 Platform:cisco WS-C2960X-48FPD-L VLAN:120
I (...) lldp_lcd: DNS 192.168.77.1 -> google.com OK (12ms)
I (...) lldp_lcd: Ping 8.8.8.8 OK (3ms)
```

---

## Proves sense switch: `tools/lldp_cdp_sender.py`

Script que fa de **switch fals** per provar el dispositiu sense equipament
de xarxa. Envia trames LLDP i/o CDP per una interfície Ethernet lliure del
PC, connectada **directament** a l'ESP32 amb un cable.

Amb `--dhcp` fa també de servidor DHCP, porta d'enllaç i "Internet" falsos.
Respon el DHCP, l'ARP, els pings i les consultes DNS, i així es pot veure
la pantalla completa amb tots els tests en OK.

```bash
python tools/lldp_cdp_sender.py --list                       # interfícies disponibles
python tools/lldp_cdp_sender.py --iface I219 --proto both    # LLDP i CDP alternats
python tools/lldp_cdp_sender.py --iface I219 --proto cdp --dhcp
python tools/lldp_cdp_sender.py --pcap prova.pcap            # desa les trames per a Wireshark
```

- Requereix **Npcap** a Windows (o libpcap a Linux/macOS) i cap paquet de
  Python addicional. Totes les opcions es mostren amb `--help`.
- ⚠️ **No l'executeu mai en una xarxa real:** trames LLDP/CDP falses o un
  servidor DHCP fals poden afectar altres equips. Per seguretat, el script
  no envia per cap interfície que tingui una IPv4 assignada (excepte
  169.254.x.x) si no s'hi afegeix `--force`. A més, ignora les peticions
  que vénen de les MAC del mateix PC.

---

## Estructura del projecte

```
├── CMakeLists.txt
├── sdkconfig.defaults
├── dependencies.lock        versions exactes dels components (generat)
├── main/
│   ├── CMakeLists.txt
│   ├── idf_component.yml    dependència espressif/lan87xx
│   ├── main.c               tot el firmware
│   └── fonts_aa.h           fonts suavitzades (generat)
├── tools/
│   ├── gen_fonts.py         genera main/fonts_aa.h a partir d'una font OTF/TTF
│   └── lldp_cdp_sender.py   switch fals per a proves
├── captures_pantalla/       fotos de la pantalla per al README
└── carcassa/                carcassa imprimible (OpenSCAD + STL)
```

### Fonts

`main/fonts_aa.h` conté glifs rasteritzats a partir de **Source Han Sans JP
Bold** (© Adobe, [SIL Open Font License 1.1](https://openfontlicense.org)).
Per regenerar-lo cal Pillow (`pip install pillow`):

```bash
python tools/gen_fonts.py SourceHanSansJP-Bold.otf main/fonts_aa.h
```

---

## Limitacions conegudes

- **VLAN a l'LLDP:** es llegeix el TLV IEEE 802.1 de subtipus 3 (*VLAN
  Name*), que porta un identificador de VLAN. El *Port VLAN ID* (PVID)
  és el subtipus 1, que encara no es llegeix. Si el switch envia diverses
  VLAN, es mostra l'última.
- **Descripcions de port:** es guarden fins a 63 caràcters.
- **Proves en obtenir IP:** el ping i el DNS es poden executar dues vegades
  seguides.
