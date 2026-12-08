# Carcassa imprimible

Carcassa de dues peces per al comprovador, dissenyada amb OpenSCAD
([`carcassa.scad`](carcassa.scad)). És paramètrica: totes les mides són
variables al principi del fitxer.

**Mida exterior:** 87 × 58,5 × 40 mm (v1).

| Peça | Fitxer | Contingut |
|------|--------|-----------|
| Tapa | `tapa.stl` | Finestra de la pantalla, polsadors EN/BOOT, interruptor, USB-C de càrrega, finestra per al USB-C de l'ESP32 (per reprogramar) i ESP32 |
| Safata | `safata.stl` | LAN8720 amb el RJ45, bateria 18650 i shield de càrrega Wemos |
| Botons | `botons.stl` | 2 botons per als polsadors EN i BOOT |

## Impressió (Bambu Lab P2S)

- **Orientació:** els STL ja surten en la posició d'impressió.
  - La tapa va **de cara al llit**, perquè la cara de la pantalla quedi llisa.
  - La safata va amb el terra al llit.
  - Els botons van drets.
- **Suports:** no en calen. Els forats laterals (RJ45, interruptor i USB-C)
  són ponts curts.
- **Material:** PETG, recomanat perquè hi ha una bateria de liti a dins i
  aguanta més la calor que el PLA. També serveix el PLA.
- **Paràmetres:** capa de 0,2 mm, 3 perímetres i un 15 % de farciment.
- **Botons:** imprimiu-los a 0,12 mm i amb vora de 5 mm (*brim*), perquè
  són molt petits.

## Muntatge

| Material | Quantitat |
|----------|-----------|
| Cargol M2 × 5 autoroscant (ESP32 a la tapa) | 4 |
| Cargol M2,5 × 6 autoroscant (LAN8720 a la safata) | 2 |
| Cargol M2,5 × 12 autoroscant, cap de 4,5 mm (tancament, per sota) | 4 |

1. **Safata:**
   - Cargoleu el LAN8720 amb el RJ45 encarat a l'obertura.
   - Poseu la 18650 als bressols. Fixeu-la amb una mica de cinta de doble
     cara, o amb cola tèrmica als extrems.
   - Feu lliscar el shield Wemos per les guies del fons, amb els components
     encarats a la paret.
2. **Tapa:**
   - Poseu els botons als forats.
   - Cargoleu l'ESP32 amb la pantalla contra la finestra.
   - Feu lliscar la plaqueta USB-C per les ranures fins a la paret.
   - Encaixeu l'interruptor al forat lateral.
3. **Cablatge i tancament:** connecteu els cables, tanqueu la carcassa i
   cargoleu-la per sota.

## Mides de partida i què cal comprovar

Les mides surten de:
- el model STEP del LAN8720;
- les mides publicades de la placa ideaspark (59,6 × 31,5 mm);
- les fotos de la plaqueta USB-C (12 × 15 mm);
- mesures de carcasses existents per a la mateixa placa: finestra, polsadors
  i forats de fixació.

El disseny és original i no reutilitza cap geometria d'aquestes carcasses.

Valors que potser caldrà ajustar després de la primera prova:

| Variable | Valor | Què és |
|----------|-------|--------|
| `esp_pins` | 9 | Espai sota l'ESP32 per als pins i els cables. Si la placa no té pins soldats, poseu-hi 3: la caixa baixa 6 mm. |
| `btn_sw_h` | 2,0 | Alçada dels polsadors de la placa: defineix la llargada dels botons. |
| `usbb_off` | 1,65 | Alçada del connector USB-C sobre la plaqueta. |
| `espusb_off` | 1,0 | Alçada del USB-C de l'ESP32 sobre la cara de la placa (finestra de 12,6 × 7 mm; `espusb_on = false` per treure-la). |
| `sw_l`, `sw_h` | 13,2 × 8,6 | Forat de l'interruptor basculant KCD11 de 15 × 10 mm. |
| `lip_cl` | 0,3 | Joc per costat de l'encaix tapa/safata. Si queda fluix, 0,2; si no entra, 0,4. |

**Consell:** abans d'imprimir la tapa sencera, imprimiu-ne només els 3 mm de
dalt per comprovar la finestra, els polsadors i els forats de l'ESP32. Ho
podeu fer tallant l'objecte a Bambu Studio.

## Exportar els STL

```bash
openscad -D 'part="tapa"'   -o tapa.stl   carcassa.scad
openscad -D 'part="safata"' -o safata.stl carcassa.scad
openscad -D 'part="botons"' -o botons.stl carcassa.scad
```
