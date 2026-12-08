// ═══════════════════════════════════════════════════════════════
// Carcassa per al comprovador de preses LLDP/CDP (ESP32 ideaspark)
// Disseny original i paramètric per a OpenSCAD.
//
// Dues peces que es cargolen per sota (4 × M2,5 × 12 autoroscant):
//   - tapa   : cara amb la pantalla i els polsadors EN/BOOT, interruptor
//              i USB-C de càrrega. Porta l'ESP32 cargolat (4 × M2 × 5).
//   - safata : LAN8720 amb el RJ45, bateria 18650 i shield de càrrega.
//
// Nivells (de baix a dalt):
//   terra │ LAN8720 + 18650 (costat a costat) │ pins de l'ESP32 │ ESP32 │ tapa
//
// Exportar (o fer servir carcassa/exporta.sh):
//   openscad -D 'part="tapa"'   -o tapa.stl   carcassa.scad
//   openscad -D 'part="safata"' -o safata.stl carcassa.scad
//   openscad -D 'part="botons"' -o botons.stl carcassa.scad
//
// Mides tretes de: model STEP del LAN8720, mides publicades de la placa
// ideaspark (59,6 × 31,5 mm) i mesures de carcasses existents per a la
// mateixa placa (finestra de pantalla, polsadors i forats de fixació).
// ═══════════════════════════════════════════════════════════════

part = "muntatge";   // "tapa" | "safata" | "botons" | "muntatge" | "explotat"

$fn = 48;
e   = 0.01;

// ── Caixa ───────────────────────────────────────────────────────
T    = 2.0;     // gruix de les parets
FL   = 1.6;     // gruix del terra
FACE = 1.6;     // gruix de la cara de la pantalla
R    = 4.5;     // radi de les cantonades exteriors
L    = 83;      // llarg interior (eix X; x=0 paret del RJ45)
W    = 54.5;    // ample interior (eix Y; y=0 costat del LAN8720)

// ── ESP32 ideaspark 1,14" ───────────────────────────────────────
esp_l   = 59.6;  esp_w = 31.5;  esp_pcb = 1.6;
esp_x0  = 2.0;   // vora de la placa (costat USB/polsadors) des de x=0
esp_hdx = 55.8;  esp_hdy = 27.4;  // forats M2, entre centres
esp_gap  = 5.2;  // de la cara de la placa a l'interior de la tapa (pantalla)
esp_pins = 9.0;  // espai sota la placa per a pins i cables (3 si no té pins)
win_l = 38.8;  win_w = 25.8;      // finestra de la pantalla
btn_d  = 5.2;                     // forats dels polsadors EN i BOOT
btn_dx = 27.9;  btn_dy = 7.85;    // respecte al centre de la placa
btn_sw_h = 2.0;                   // alçada dels polsadors sobre la placa
// finestra per al USB-C de l'ESP32 (reprogramar sense obrir la caixa);
// prou gran perquè hi entri el plàstic de la clavilla
espusb_on = true;
espusb_w = 12.6;  espusb_h = 7.0;
espusb_off = 1.0;  // centre del connector sobre la cara de la placa

// ── LAN8720 (del model STEP) ────────────────────────────────────
lan_l = 56.4;  lan_w = 27.5;  lan_pcb = 1.6;
lan_x0 = 1.2;    // vora del RJ45 des de x=0 (els LED sobresurten 3 mm)
lan_y0 = 5.5;
lan_so = 4.0;    // alçada dels suports (marge per als pins i tetons del RJ45)
lan_hx = 3.5;  lan_hdy = 11;      // forats Ø3: x des de la vora, ±y del centre
rj_w = 16.04;  rj_h = 13.5;

// ── Bateria 18650 (soldada al shield) ───────────────────────────
bat_d  = 19.4;   // amb marge per a la funda
bat_x0 = 5.6;
bat_len = 68;

// ── Shield de bateria Wemos D1 mini ─────────────────────────────
sh_w = 34.2;  sh_h = 25.6;  sh_pcb = 1.2;
sh_x = L - 7.5;  // cara de la placa; components cap a la paret

// ── Interruptor basculant 15 × 10 (KCD11) i USB-C de càrrega ────
sw_l = 13.2;  sw_h = 8.6;  sw_x = 68.5;   // forat a la paret lateral (y=W)
usb_w = 9.4;  usb_h = 3.6;  usb_z = 33.5; // forat a la paret del fons (x=L)
usbb_w = 12;  usbb_l = 15;  usbb_pcb = 1.6;  // plaqueta USB-C 12 × 15 mm
usbb_off = 1.65;   // del centre del connector a la cara de dalt de la plaqueta

// ── Cargols de tancament ────────────────────────────────────────
col_d = 6.4;  col_in = 2.0;       // columnes a les cantonades interiors
scr_d = 2.9;  scr_pilot = 2.2;  scr_head = 4.8;  scr_len = 12;

// ── Encaix tapa / safata ────────────────────────────────────────
lip_h  = 2.5;    // alçada del faldó de la tapa que entra a la safata
lip_t  = 1.2;    // gruix del faldó
lip_cl = 0.3;    // joc per costat (FDM: 0,2 ajustat, 0,3 normal)

// ── Alçades derivades ───────────────────────────────────────────
Z_BAT  = FL + bat_d;                       // part de dalt de la bateria
ESP_B  = Z_BAT + 1.5 + esp_pins;           // cara de sota de l'ESP32
ESP_T  = ESP_B + esp_pcb;
Z_IN   = ESP_T + esp_gap;                  // interior de la tapa
H      = Z_IN + FACE;                      // alçada total
ZS     = 23;                               // unió tapa / safata
LAN_T  = FL + lan_so + lan_pcb;            // cara de dalt del LAN8720
esp_cx = esp_x0 + esp_l / 2;
esp_cy = W / 2;
cols = [[col_in, col_in], [L - col_in, col_in],
        [col_in, W - col_in], [L - col_in, W - col_in]];

echo(str("Mida exterior: ", L + 2*T, " × ", W + 2*T, " × ", H, " mm"));

// ═══════════════════════════════════════════════════════════════
module rbox(x0, y0, x1, y1, z0, z1, r) {
    r = max(r, 0.5);
    hull() for (x = [x0 + r, x1 - r], y = [y0 + r, y1 - r])
        translate([x, y, z0]) cylinder(r = r, h = z1 - z0);
}
module outer(z0, z1) rbox(-T, -T, L + T, W + T, z0, z1, R);
module inner(z0, z1) rbox(0, 0, L, W, z0, z1, R - T);

// ── Safata ──────────────────────────────────────────────────────
module safata() {
    difference() {
        union() {
            difference() { outer(0, ZS); inner(FL, ZS + e); }
            // suports del LAN8720: 2 amb forat (Ø3) i 2 de recolzament
            for (s = [-1, 1]) {
                translate([lan_x0 + lan_hx, lan_y0 + lan_w/2 + s*lan_hdy, 0])
                    cylinder(d = 5.5, h = FL + lan_so);
                translate([lan_x0 + 46, lan_y0 + lan_w/2 + s*(lan_w/2 - 1.35), 0])
                    cylinder(d = 2.4, h = FL + lan_so);
            }
            // bressols de la bateria
            for (x = [bat_x0 + 12, bat_x0 + bat_len - 16])
                difference() {
                    // comença després de la vora del LAN8720 (deixa 0,8 mm)
                    translate([x, lan_y0 + lan_w + 0.8, 0])
                        cube([4, W - (lan_y0 + lan_w + 0.8), FL + 8]);
                    translate([x - e, W - 0.4 - bat_d/2, FL + bat_d/2])
                        rotate([0, 90, 0]) cylinder(d = bat_d, h = 4 + 2*e);
                }
            // guies del shield (agafen la placa pels costats)
            for (s = [-1, 1])
                translate([sh_x - 1.6, W/2 + s*(sh_w/2 + 0.5) - 1.75, 0])
                    difference() {
                        cube([sh_pcb + 3.2, 3.5, FL + 16]);
                        translate([1.6 - 0.2, (s < 0 ? 1.75 : -e), FL])
                            cube([sh_pcb + 0.4, 1.75 + e, 20]);
                    }
            // columnes dels cargols
            for (c = cols) translate([c[0], c[1], 0]) cylinder(d = col_d, h = ZS);
        }
        // forats pilot del LAN8720 (cargol M2,5 autoroscant)
        for (s = [-1, 1])
            translate([lan_x0 + lan_hx, lan_y0 + lan_w/2 + s*lan_hdy, FL])
                cylinder(d = scr_pilot, h = lan_so + e);
        // obertura del RJ45
        translate([-T - e, lan_y0 + lan_w/2 - (rj_w + 0.8)/2, LAN_T - 0.2])
            cube([T + 2*e + 1, rj_w + 0.8, rj_h + 0.8]);
        // cargols de tancament: avellanat per sota + pas
        for (c = cols) translate([c[0], c[1], 0]) {
            translate([0, 0, -e]) cylinder(d = scr_head + 0.4, h = ZS - 6);
            cylinder(d = scr_d, h = ZS + e);
        }
    }
}

// ── Tapa ────────────────────────────────────────────────────────
module tapa() {
    difference() {
        union() {
            difference() { outer(ZS, H); inner(ZS - e, Z_IN); }
            // faldó d'encaix dins de la safata (joc lip_cl per costat)
            difference() {
                rbox(lip_cl, lip_cl, L - lip_cl, W - lip_cl, ZS - lip_h, ZS + e, R - T - lip_cl);
                rbox(lip_cl + lip_t, lip_cl + lip_t, L - lip_cl - lip_t, W - lip_cl - lip_t,
                     ZS - lip_h - 1, ZS + 1, R - T - lip_cl - lip_t);
                // retalls: columnes dels cargols de la safata, RJ45 i shield
                for (c = cols) translate([c[0], c[1], ZS - lip_h - 1])
                    cylinder(d = col_d + 2*lip_cl, h = lip_h + 2);
                translate([lan_x0 - 1, lan_y0 + lan_w/2 - (rj_w + 0.8)/2, ZS - lip_h - 1])
                    cube([3, rj_w + 0.8, lip_h + 2]);
                translate([L - 3, W/2 - sh_w/2, ZS - lip_h - 1])
                    cube([4, sh_w, lip_h + 2]);
            }
            // columnes dels cargols
            for (c = cols) translate([c[0], c[1], ZS]) cylinder(d = col_d, h = Z_IN - ZS);
            // suport de la plaqueta USB-C: dues parets amb ranura (entra lliscant)
            for (s = [-1, 1])
                difference() {
                    translate([L - usbb_l - 1, W/2 + (s < 0 ? -usbb_w/2 - 1.85 : usbb_w/2 - 0.65),
                               usb_z - usbb_off - usbb_pcb - 1.2])
                        cube([usbb_l + 1 + e, 2.5, Z_IN - (usb_z - usbb_off - usbb_pcb - 1.2) + e]);
                    translate([L - usbb_l - 2, W/2 + (s < 0 ? -usbb_w/2 - 0.25 : usbb_w/2 - 0.65 - e),
                               usb_z - usbb_off - usbb_pcb - 0.15])
                        cube([usbb_l + 2, 0.9 + e, usbb_pcb + 0.3]);
                }
            // suports de l'ESP32
            for (sx = [-1, 1], sy = [-1, 1])
                translate([esp_cx + sx*esp_hdx/2, esp_cy + sy*esp_hdy/2, ESP_T])
                    cylinder(d = 4.5, h = Z_IN - ESP_T + e);
        }
        // finestra de la pantalla, amb xamfrà per fora
        hull() {
            translate([esp_cx - win_l/2, esp_cy - win_w/2, Z_IN - e]) cube([win_l, win_w, e]);
            translate([esp_cx - win_l/2 - 1.2, esp_cy - win_w/2 - 1.2, H]) cube([win_l + 2.4, win_w + 2.4, e]);
        }
        // polsadors EN i BOOT
        for (s = [-1, 1])
            translate([esp_cx - btn_dx, esp_cy + s*btn_dy, Z_IN - 1])
                cylinder(d = btn_d, h = FACE + 2);
        // forats pilot de l'ESP32 (M2 autoroscant)
        for (sx = [-1, 1], sy = [-1, 1])
            translate([esp_cx + sx*esp_hdx/2, esp_cy + sy*esp_hdy/2, ESP_T - e])
                cylinder(d = 1.8, h = Z_IN - ESP_T - 0.4);
        // forats pilot dels cargols de tancament
        for (c = cols) translate([c[0], c[1], ZS - e]) cylinder(d = scr_pilot, h = scr_len - 5);
        // interruptor (paret lateral, costat de la bateria)
        translate([sw_x - sw_l/2, W - 1, (ZS + Z_IN)/2 - sw_h/2]) cube([sw_l, T + 2, sw_h]);
        // USB-C de l'ESP32 (paret del RJ45)
        if (espusb_on)
            translate([-T - 1, esp_cy, ESP_T + espusb_off]) rotate([0, 90, 0])
                hull() for (s = [-1, 1]) translate([0, s*(espusb_w - espusb_h)/2, 0])
                    cylinder(d = espusb_h, h = T + 2);
        // USB-C de càrrega (paret del fons)
        translate([L - 1, W/2, usb_z]) rotate([0, 90, 0])
            hull() for (s = [-1, 1]) translate([0, s*(usb_w - usb_h)/2, 0])
                cylinder(d = usb_h, h = T + 2);
    }
}

// ── Botons EN / BOOT ────────────────────────────────────────────
module boto() {
    top = 0.8;                                   // sobresurt de la tapa
    nub = esp_gap - btn_sw_h - 0.8 - 0.2;        // fins al polsador
    cylinder(d = btn_d - 0.4, h = top + FACE);                 // tija
    translate([0, 0, top + FACE]) cylinder(d = btn_d + 1.6, h = 0.8);  // pestanya
    translate([0, 0, top + FACE + 0.8]) cylinder(d = 3, h = nub);      // empenyedor
}
module botons() { for (i = [0, 1]) translate([i * 10, 0, 0]) boto(); }

// ── Peces per imprimir / vistes ─────────────────────────────────
if (part == "safata") safata();
else if (part == "tapa") translate([0, 0, H]) rotate([180, 0, 0]) tapa();  // cara al llit
else if (part == "botons") botons();
else if (part == "explotat") { safata(); translate([0, 0, 25]) tapa(); }
else if (part == "muntatge") { safata(); tapa(); }
