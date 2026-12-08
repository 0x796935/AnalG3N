# Termux-fältpaket — odji-mods från en telefon (N3)

> En Android-telefon med [Termux](https://termux.dev) (F-Droid-versionen, inte
> Play Store) + USB-C OTG + N3-goggles. Ingen dator i fält.
>
> **Status: oprövat 2026-12-06.** Ingen telefon har kört detta mot en N3 ännu.
> Det som är känt ligger i [README-manager.md](README-manager.md); allt nedan
> märkt **UNVERIFIED** måste bekräftas på hårdvara innan det kallas en
> procedur. Idé- och beslutsdokument:
> [falt-app-field-mods](../../analysis/falt-app-field-mods-2026-12-02.md).

## Engångsuppsättning (hemma, en gång)

Klistra in hela blocket i Termux. Det installerar bara verktygen och klonar
repot — det skriver inget till goggles.

```bash
pkg update -y && pkg install -y python git android-tools
git clone <repo-url> ~/OpenDJI
cd ~/OpenDJI
```

Byggda `.so`-filer finns **inte** i git (samma regel som resten av repot).
Gör ett av två val:

- **A (rekommenderat):** bygg på datorn med `make docker` i `mods/`, kopiera
  sedan `mods/build/` till telefonen (t.ex. via `adb push` till
  `/sdcard/Download/odji-build` och `termux-setup-storage` + `cp`), eller
- **B:** kör `odji_ctl.py install` från datorn över USB; telefonen behövs då
  bara för `apply`/`start`/`logs`.

Utan `mods/build/` fungerar alla läsande kommandon, men `install --apply`
vägrar — det är avsiktligt.

## Fältstart (varje session)

```bash
cd ~/OpenDJI

# 1. Kabel + behörighet. Godkänn USB-dialogen på telefonen.
adb devices                       # exakt en rad i state "device"
adb shell id                      # måste visa uid=0(root)

# 2. Läsande kontroll. Fungerar även utan goggles (list).
python3 mods/host/odji_ctl.py doctor
python3 mods/host/odji_ctl.py list
python3 mods/host/odji_ctl.py apply --dry-run

# 3. Skriv bara det som behövs. Allt är torrkörning utan --apply.
python3 mods/host/odji_ctl.py apply --apply
python3 mods/host/odji_ctl.py status
python3 mods/host/odji_ctl.py start --apply
python3 mods/host/odji_ctl.py logs --lines 40
```

`apply --apply` skriver bara under `/data/local/tmp/odji`. `install --apply`
skriver `/vendor` via den tvådomänsprocedur som redan finns i
`tools/vendor_push.py` (su remountar, `dji_services` skriver, su verifierar).
Den delen är **UNVERIFIED från Termux** — se benchlistan.

Kill switch och återgång till stock:

```bash
python3 mods/host/odji_ctl.py stop --apply
```

## Persistens över reboot (endast efter att sessionen fungerar)

```bash
python3 mods/host/odji_ctl.py install-persist --apply
# läs blocket kommandot skriver ut; starta sedan om goggles med strömbrytaren
# (adb reboot fungerar inte från su på N3).
adb shell cat /data/local/tmp/odji/agent.log

# ta bort exakt samma block:
python3 mods/host/odji_ctl.py uninstall-persist --apply
```

`install-persist` lägger en avgränsad rad i `/data/dji/boot-adb.sh`, tar
backup till `boot-adb.sh.odji-manager-bak` och verifierar med `sh -n`.
Runtime-stopp utan att avinstallera: `touch /data/local/tmp/odji/persist-off`
(invers: `rm` samma fil). Detaljer och exakt block:
[README-manager.md#boot-hook](README-manager.md#boot-hook-exactly-what-install-persist-writes).

## Vad som är UNVERIFIED från Termux

| # | Påstående | Hur det verifieras |
|---|---|---|
| 1 | Termux-adb når goggles över OTG utan extra libusb | `adb devices` visar en enhet i `device` |
| 2 | Termux kan läsa `/data/local/tmp/odji` och köra `apply --apply` | `status` visar rätt intent/markörer |
| 3 | Tvådomäns-push av `.so` fungerar från telefonens root-adb | `install <id> --apply` + `md5sum` |
| 4 | Session-start från telefonens adb-domän ger renderande UI | `frames` + bild; annars `stop --apply` |
| 5 | Boot-hooken överlever en riktig power-cycle | `agent.log` + `status` efter omstart |
| 6 | OTG-porten levererar ström (N3 saknar battery-sysfs) | USB-strömmätare; annars går N3 på batteri |

Ett negativt resultat bokförs scoped: metod, enhet, fw och datum — inte som
“det går inte” (AGENTS.md §1.2).

## Gränser

Endast egen hårdvara, mottagning only. Inga `/system`-skrivningar, ingen
flashing, inga blockdevices. Kill switch (`DISABLED`) och crash-guarden gäller
även från telefonen. Detta paket är ett skal över samma kommandon som
desktop-versionen — inte en separat skrivyta.
