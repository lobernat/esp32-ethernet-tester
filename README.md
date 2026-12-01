# LLDP / CDP Monitor — ideaspark ESP32 1.14"

Dispositiu basat en ESP32 que captura paquets **LLDP** i **CDP** de la xarxa,
obté configuració IP per **DHCP**, fa **ping** a internet i mostra tota la
informació en temps real a la pantalla TFT 135×240.

---

## Maquinari necessari

| Component | Model |
|-----------|-------|
| Placa ESP32 | ideaspark ESP32 1.14" ST7789 135×240 |
| Mòdul Ethernet | LAN8720 (RMII) |

---

## Pinout LCD (integrat a la placa ideaspark)

| LCD | GPIO |
|-----|------|
| MOSI | 23 |
| SCLK | 18 |
| CS | 15 |
| DC | 2 |
| RST | 4 |
| BLK | 32 |

---

## Pinout LAN8720 → ESP32

> ⚠️ GPIO18 i GPIO23 els comparteixen la LCD (SCLK/MOSI) i el LAN8720
> (MDC/MDIO per defecte). El codi reassigna MDC a **GPIO14** i MDIO a **GPIO13**.

| Pin LAN8720 | GPIO ESP32 | Funció RMII |
|-------------|-----------|-------------|
| TX1 | 22 | RMII_TXD1 |
| TX0 | 19 | RMII_TXD0 |
| TX-EN | 21 | RMII_TX_EN |
| RX0 | 25 | RMII_RXD0 |
| RX1 | 26 | RMII_RXD1 |
| CRS | 27 | RMII_CRS_DV |
| nINT/RETCLK | **0** | Rellotge 50 MHz PHY → ESP32 |
| MDC | **14** | SMI MDC (reassignat) |
| MDIO | **13** | SMI MDIO (reassignat) |
| NRST | **5** | Reset PHY |
| VCC | 3.3 V | |
| GND | GND | |
| NC | — | No connectar |

### Notes de muntatge

- **GPIO0 / RETCLK:** GPIO0 també és el botó BOOT. Solda el fil al pad de
  GPIO0 del botó BOOT (el costat que *no* va a GND).
- **NRST pull-down:** Afegeix una resistència de **10 kΩ entre NRST i GND**
  perquè el LAN8720 no emeti el rellotge de 50 MHz durant l'arrencada de
  l'ESP32 (evita entrar en mode download).

---

## Protocols suportats

| Protocol | Encapsulació | MAC destí | Switches |
|----------|-------------|-----------|---------|
| **LLDP** | EtherType `0x88CC` | `01:80:C2:00:00:0E` | Tots (FortiSwitch, HP, Juniper…) |
| **CDP** | LLC/SNAP `0x2000` | `01:00:0C:CC:CC:CC` | Cisco i compatibles |

Camps detectats:

| Camp | LLDP TLV | CDP TLV |
|------|----------|---------|
| Device (nom switch) | type 5 — System Name | `0x0001` Device ID |
| Port | type 2 — Port ID | `0x0003` Port ID |
| PortDescription | type 4 — Port Description | `0x0006` Platform |
| **VLAN ID** | type 127, OUI `00:80:C2`, subtype `03` (PVID) | `0x000A` Native VLAN |

---

## Compilació i flash

```bash
# Primera vegada
idf.py set-target esp32
idf.py build
idf.py -p COM3 flash monitor

# Si cal netejar la caché del build
idf.py fullclean && idf.py build
```

### sdkconfig.defaults

```
CONFIG_ETH_USE_ESP32_EMAC=y
CONFIG_ETH_PHY_LAN87XX=y
CONFIG_ESP_NETIF_L2_TAP=y
CONFIG_ESP_MAIN_TASK_STACK_SIZE=8192
CONFIG_SPI_MASTER_IN_IRAM=y
CONFIG_LWIP_ICMP=y
```

---

## Màquina d'estats i pantalles

El firmware té 4 estats que es transicionen automàticament:

```
Arrencada
    │
    ▼
NO_CABLE ──── cable connectat ──► ACQUIRING
    ▲                                  │
    │                         DHCP + LLDP/CDP rebuts
    │                                  │
    │                                  ▼
    │◄── cable tret (sense dades) ── CONNECTED
    │                                  │
    │                         cable tret (amb dades)
    │                                  ▼
    │                            DISCONNECTED
    │                                  │
    └◄──────── cable reconnectat ──────┘
                                       │
                                   ACQUIRING
```

---

## Previsualització de les pantalles (135×240 portrait)

### 1. NO_CABLE — Esperant connexió

```
┌─────────────────┐
│ LLDP / CDP Mon. │  ← Capçalera grisa
├─────────────────┤
│                 │
│  ┌───────────┐  │  ← Presa RJ45 blanca
│  │▓▓▓▓▓▓▓▓▓▓│  │    amb 8 contactes
│  └─────┬─────┘  │
│   ···anells···  │  ← 2 anells sonar cyan
│      pulsants   │    s'expandeixen lentament
│                 │
│    No cable     │  ← Text gran x2 blanc
│    detected     │
│  Connecta cable │  ← Instrucció petita
│    de xarxa     │
│  ════════════   │  ← Punt cyan amb cua
│                 │    que escombra la pantalla
└─────────────────┘
```

### 2. ACQUIRING — Capturant paràmetres

```
┌─────────────────┐
│ LLDP/CDP Mon. / │  ← Capçalera cyan + girador
├─────────────────┤
│ [ ] Switch      │  ← Badge + label
│ ///             │  ← Girador mentre espera
├─────────────────┤
│ Port            │
│ ---             │  ← "---" fins rebre dades
├─────────────────┤
│ ---             │  ← PortDesc
│ VLAN: ---       │
├─────────────────┤
│ -- Xarxa --     │
│ IP:             │
│ 10.255.1.100    │  ← Verd quan obtingut
│ GW:             │
│ 10.255.1.1      │
│ DNS:            │
│ 10.255.0.1      │
│ Internet:       │
│ / 8.8.8.8...    │  ← Girador mentre fa ping
└─────────────────┘
```

### 3. CONNECTED — Dades completes

```
┌─────────────────┐
│ LLDP/CDP Mon.   │  ← Capçalera cyan
├─────────────────┤
│ [LLDP] Switch   │  ← Badge cyan (o taronja CDP)
│                 │
│ SW03            │  ← Nom switch GRAN
│                 │    x3 si ≤5 cars (24px)
│                 │    x2 si ≤8 cars (16px)
├─────────────────┤
│ Port            │
│ port37          │  ← Port GRAN groc
├─────────────────┤
│ port37          │  ← PortDesc petit
│ VLAN: 100       │  ← VLAN cyan (si present)
├─────────────────┤
│ -- Xarxa --     │
│ IP:             │
│ 10.255.1.100    │  ← IP en verd
│ GW:             │
│ 10.255.1.1      │
│ DNS:            │
│ 10.255.0.1      │
│ Internet:       │
│ OK  8.8.8.8     │  ← Verd si internet OK
└─────────────────┘    Vermell si NO
```

### 4. DISCONNECTED — Cable tret, dades conservades

```
┌─────────────────┐
│ ! DESCONNECTAT !│  ← Capçalera taronja
├─────────────────┤
│ [LLDP] Switch   │  ← Mateixa distribució
│                 │    que CONNECTED però
│ SW03            │    tot en gris esvaït
├─────────────────┤
│ Port            │
│ port37          │
├─────────────────┤
│ port37          │
│ VLAN: 100       │
├─────────────────┤
│ -- Xarxa --     │
│ IP:             │
│ 10.255.1.100    │  ← Última IP coneguda
│ GW:             │
│ 10.255.1.1      │
│ DNS:            │
│ 10.255.0.1      │
│ Internet:       │
│ OK  8.8.8.8     │  ← Últim estat ping
└─────────────────┘
```

---

## Sortida UART esperada

```
I (1234) lldp_lcd: LAN8720 OK (promiscu activat)
I (2345) lldp_lcd: Ethernet CONNECTAT → ACQUIRING
I (4567) lldp_lcd: IP:10.255.1.100 GW:10.255.1.1 DNS1:10.255.0.1 DNS2:8.8.8.8
I (6789) lldp_lcd: LLDP -> Device:SW03 Port:port37 Desc:port37 VLAN:100
I (7890) lldp_lcd: Ping 8.8.8.8 OK (23ms)
```

---

## Comportament del ping

- S'inicia automàticament quan s'obté IP
- Es repeteix cada **30 segons**
- 4 intents, timeout 2 s cadascun
- Si almenys 1 respon → `OK  8.8.8.8` en verd
- Si cap respon → `NO  8.8.8.8` en vermell
- En desconnectar el cable → estat resetejat a `---`

---

## Estructura del projecte

```
LLDP_esp32/
├── CMakeLists.txt
├── sdkconfig.defaults
├── main/
│   ├── CMakeLists.txt
│   └── main.c          ← Tot en un sol fitxer
└── README.md
```

`main.c` conté en ordre:
1. Includes i defines (GPIO, colors, estats)
2. Font 8×8 ASCII i framebuffer
3. Funcions de dibuix (icones, animacions)
4. `render_no_cable()` — animació d'espera
5. `render_acquiring()` — captura en curs
6. `render_info()` — layout unificat CONNECTED/DISCONNECTED
7. Parser LLDP i CDP (amb VLAN)
8. Ping 8.8.8.8 asíncron
9. Event handlers (ETH, IP) i màquina d'estats
10. Init LCD, init Ethernet, `app_main`
