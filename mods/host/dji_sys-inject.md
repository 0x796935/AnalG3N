# dji_sys-M1 runbook — injicera moddar i dji_sys (PC-sidans wire-DUML-vy)

> **⚠️ INCIDENT 2026-12-06 (N3) — kausaliteter nedgraderade per adv24-usb:**
>
> 1. **MI4-döden i 9-interface-kompositionen (med adb):** efter `boot-adb.sh`
>    (rndis,mass_storage,bulk,acm,adb) ger `IF3..IF7` ETIMEDOUT. Mekanismen
>    "stelt ffs-handtag i dji_sys" är **konsistent men inte isolerad**
>    (adv24-usb Q2): 00/82-pusherns sekvensräknare var kontinuerlig genom
>    dödsfönstret (seq 0x7e → 0x11b1, ~4 400 pushar @ ~1,6 Hz — processen
>    levde), och en ctl-omstart reparerade flödet (seq reset 0x11b1 → 0x001a).
>    Men ingen fd-/kernel-artefakt är committerad; alternativ (router/socket-
>    state, mb-socklar, stallad IN-EP) är inte uteslutna. Onset av
>    transportdöden: **19:41:21** — **före** odji-sys.sh-körningarna
>    20:23–20:25, som svarade normalt (20:28–20:29); 20:31:23 ETIMEDOUT är
>    stall-signatur, inte bussförlust-signatur (ENODEV). Utlösande steg
>    **obestämt**; kandidater: boot-adb.sh:s UDC-cykel, odji-sys.sh, idle-väg.
> 2. **Fixen = init-omstart av dji_sys:** `setprop ctl.stop dji_sys` +
>    `setprop ctl.start dji_sys` reparerar flödet — **bevisat live**
>    (00/82-pushes återkom omedelbart). Ingen power-cycle behövs för detta.
> 3. **pidof-kill via odji-sys.sh i RCE-kontext:** "killen gav bussförlust" är
>    **ej bevisad kausalitet** (adv24-usb Q3) — inget committerat spår av
>    själva kill-kommandot, odji-sys.sh:s innehåll saknas i repot, och enheten
>    svarade normalt efter skriptkörningarna; "lsusb tom" saknar committerad
>    artefakt. Kausaliteten nedgraderas till tidsligt samband. Power-cycle
>    efter kill i RCE-kontext förblir försiktighetsregeln. (12-03:s
>    `ctl.stop`-bänktest var säkert — skillnaden är oresolverad.)
>
> **Domän-läxan står fast:** relaunch från adb-su ger ingen övergång
> (processen = `u:r:su:s0`, hooks EPERM). **Exec-ytan är väsen:** LD_PRELOAD
> från `/data/local/tmp` gav ingen modladdning — men "hoppas över **tyst** av
> linkern (exec-mmap nekas)" är **ogvisad mekanism** (adv24-usb Q4): binärens
> felväg är FATAL ("CANNOT LINK EXECUTABLE" → Exit(1)); tystheten är
> operatörens synvinkel (utmatningen landar i dji_sys-launch.out), ingen
> skip-path har påvisats. Loader + moddar ska ligga i `/vendor` (bevisat
> 12-06); listor/loggar i `/data/local/tmp/odji/` fungerar. Filnamn i
> `preload.dji_sys.list` måste matcha /vendor-filerna exakt
> (`mod_duss-probe.so` med streck). duss-probe-modden laddar fint i dji_sys
> (19:40) men hooks i su:s0 = EPERM; verifiering i dji_services **ej
> genomförd** (transportdöden inträffade dessförinnan); stats-raden
> ("seen=409 match=0") är ej processattribuerad i repot (adv24-usb Q5).

**Vad som är beprövat:** dji_sys tål ren stop/start — bänktest 2026-12-03
(`analysis/goal-status-2026-12-03.md` #30/#32): `ctl.stop dji_sys` dödade bara
routerns 3 egna mb-socklar, UI + moddar överlevde; `setprop dji.system_service 1`
återgav 14/14 mb-socklar. Mekanismen är samma M1-mönster som UI-injektionen
(`install_mods.py`), målprocessen är `/system/bin/dji_sys` (init: `dji_system.rc`,
user root, trigger `dji.system_service=1/0`).

**Vad som är oprövat:** duml-probe-moden i dji_sys har aldrig körts — detta
dokument är runbooken för det testet.

## Varför dji_sys

duml-probe i UI-processen ser **enhets-side DUML**; dji_sys äger de mb-socklar
som PC-sidans DUML går via (14 st., varav 3 är routerns egna och dör vid
stop). En duml-probe-instans i dji_sys = PC-sidans wire-vy utan att röra
UI-processen — renare än sdrs_agent (ingen init-rc, okänd förälder).

## Steg (root adb, efter att UI-M1 redan står och field_daemon kör)

1. **Pusha loader + duml-probe** (om ej redan): `python3 mods/host/install_mods.py`
   — samma filer, samma `/data/local/tmp/odji/`-yta.
2. **Bänk-baseline:** `adb shell 'ls /data/local/tmp/\*.sock 2>/dev/null | wc -l'`
   → förväntat 14.
3. **Stoppa init-tjänsten:** `adb shell 'setprop ctl.stop dji_sys'` → mb 14→11.
4. **Döda strays:** `adb shell 'pidof dji_sys'` + `kill` om pid finns kvar.
5. **Starta manuellt med preload** (samma env-mönster som UI-M1, se
   `install_mods.py` "stop <name>, then relaunch <exe> from the root shell
   with LD_PRELOAD"): från root-skal,
   `LD_PRELOAD=/data/local/tmp/odji/libodji_loader.so nohup /system/bin/dji_sys >/dev/null 2>&1 &`
   — preload.list för dji_sys-instansen bör innehålla **endast duml-probe**
   (resource-redirect m.m. är UI-specifik; håll listan minimal i målprocessen).
6. **Verifiera:** `adb shell 'cat /proc/$(pidof dji_sys)/maps | grep odji'`
   → loader + mod_duml_probe.so; mb-socklar tillbaka; probe-loggen
   (`/data/local/tmp/odji/duml-probe.log`) får rader när PC-sidan snackar DUML.
7. **Återhämtning när som helst:** `adb shell 'kill $(pidof dji_sys);
   setprop dji.system_service 1'` → init startar stock dji_sys, 14/14 mb.

## Risker och regler

- dji_sys är **avstängningsorkestratorn** (8 `system("…power off cmd to
  sdrs_agent…")`-anrop i dekompilatet): en dji_sys-RESTART resetar inte dien,
  men döda inte dji_sys vid power-off-läge — bänktestet gjordes vid rinnande
  enhet. (`analysis/die-wire-path-sdrs-agent-2026-12-02.md` §6.)
- Inga `/system`-skrivningar: injektionen är env-only, reverted vid varje
  init-omstart av tjänsten (det är poängen med M1).
- SELinux: dji_sys kör som root i sin egen domän — om dlopen av
  /data-local-tmp-filer nekas (som i `su:s0`-UI-fallet, se
  `analysis/track-g-linked-2026-12-03.md`) är det nästa hypoTES att testa,
  inte en vägg.

## Uppdatering 2026-12-03 kväll: första försöket + fork-server-fyndet

**Försöket:** ctl.stop dji_sys → mb 14→11 (beprövat) → manuell nohup-relaunch
med `LD_PRELOAD=loader:mod_duml-probe.so`. Resultat: **fork-storm** — dji_sys
är en fork-server (duss44-workers, tre+ loader-startar: 12548/12600/12603/
13201–13219 …); varje worker ärvde preloaden och laddade ALLA 5 moddar,
loggade till samma filer och dog med adb-skalet. mb stannade på 11.

**Återhämtning (fungerade exakt enligt runbook):** `setprop
dji.system_service 1` → init startade stock-dji_sys → **mb 14/14**.
UI:n (2111) opåverkad. Ingen /system-skrivning gjordes.

**Loader v2 (kvällens fix, på enheten sedan 21:4x):** per-process-lista —
`dji_glasses` behåller historiskt beteende (alla .so i mods-katalogen);
**alla andra exen laddar mods ENDAST via `preload.<exe>.list`** (en
basnamn eller full sökväg per rad); fil saknas = 0 mods. Verifierat live
med `/system/bin/sh` som oskyldigt testexempel: utan lista → "mods: none
for sh", med lista → per-mod skip-rader. Gamla loadern lever kvar
mappad i UI:n (2111) tills nästa UI-M1.

**Nästa försök (kräver skärm-/fältbeslut då det rör routern igen):**
preload.dji_sys.list ska innehålla `mod_duml-probe.so`; förväntat =
mb 14 med probe i dji_sys-main + duss-workers med 0 mods; om workrar
även de bär probe:n → duml-probe.log får PC-sidans wire-DUML. Frågan
"vem äger mb-socklarna, main eller worker?" är öppen — prova probe i
huvudet först, workrar utan.

**Negativt-fynd-formen:** ingen fungerande dji_sys-injektion hittad via
nohup-M1 den 2026-12-03 (fork-storm + adb-teardown); per-process-lista +
setsid-detach oprövat mot dji_sys.

## Försök 2 (samma kväll): per-process-lista aktiv — dji_sys laddar ändå inget

`preload.dji_sys.list` (basnamn `mod_duml-probe.so`) + setsid/nohup-relaunch →
mb stannade på 11, **inga loader-rader med `exe dji_sys`** — men dji_sys:s egna
`system()`-barn (`sh`, `cat /data/dji/amt/state`) FICK loadern och no-op:ade
korrekt ("mods: none for sh/cat" i loader.log = v2-filtreringen fungerar
i praktiken). Slutsats: dji_sys-main (ELF, 1,7 MB, /system/bin/dji_sys)
kommer aldrig fram till vår ctor med preloaden intakt — trolig
**SELinux-domäntransition** (dji_services) som rensar/nekjar /data-LD_PRELOAD
(lt-logd/avc är oprövat), eller re-exec via sh före ctor-loggen.

**Läge efter försök 2 + 2:a återställningen:** mb 14/14 via `setprop
dji.system_service 1`, UI (2111) levde genom allt, skärmen tändes
(2047) under testet, daemonen återdimmar.

**Negativ-formen:** ingen väg till M1-i-dji_sys hittad via env-preload den
2026-12-03 (main-processen når aldrig vår ctor; fork-workers no-op:ar korrekt);
oprövade vägar: avc-logg-analys med skärm på, wrapper-binär på /data med
dji_services-kompatibel kontext (kräver runcon = nekat tidigare),
`setprop dji.system_service 0/1`-timing-mönster.

## KORRIGERING 2026-12-03 (adversarial review mot n3-domain-preserving-injection)

Detta dokuments M1-mönster (nohup-relaunch från `su`-skal med LD_PRELOAD) är
**felmetod och ogiltigförklaras** av `analysis/n3-domain-preserving-injection-
2026-12-03.md` §1: binären ärvmer su:s0-domänen, och su:s0 har **ingen DCS/dudd-
åtkomst** — "connection failed"-rutan (användaren, 21:3x) = domänfelet, ej
dji_sys-inkonsistensen. Alla tre kvällsrelaunches (försök 1, 2 och 3) körde i
su:s0 och var dödsdömda oavsett sockel-/fork-läge. Den enda domänbevarande
injektionsvägen på N3 retail = init-relaunch (ctl.start) eller en av de fyra
öppna vägarna i n3-domain-preserving-injection (UI-RCE, skrivbar plugin-path,
crash_dump, kärnskrivning). Beviskedjan i detta dokument ovan (bänktest,
fork-storm, mb-tal) är fortfarande giltig — metodens domän är det som saknades.

## DUSS-probe: fånga WMS `0x510003` i dji_sys (redo, ej körd)

`mod_duss_probe.so` inline-hookar `duss_event_handle_one` i
`libduml_frwk.so` med en **forwarding trampoline** (`hookkit.h`): den loggar
DUSS-headern och dumpar payloaden för `msg_id=0x510003` (WMS-länktabellen) och
anropar sedan originalet. Host-test: `test_duss_probe: OK`.

**Ett-kommando-variant (rekommenderad):**

```sh
python3 mods/host/duss_capture.py --plan        # granska, ändrar inget
python3 mods/host/duss_capture.py --run --yes   # stoppar dji_sys, startar
                                                # med loadern, väntar på
                                                # 0x510003, pullar + parsar,
                                                # återställer i finally
```

Verktyget gör stegen 1–6 nedan automatiskt och kör
`duss_link_table.py --raw` på den pullade filen. `--plan` är default och
kräver inget `--yes`.

Manuella stegen (referens):

Steg när fält/bench är tillgängligt (samma M1-mönster som ovan):

1. Bygg/pusha `mod_duss_probe.so` till `/data/local/tmp/odji/mods/`.
2. Skriv `preload.dji_sys.list` med **bara** `mod_duss_probe.so`.
3. `setprop ctl.stop dji_sys`, döda stray, starta manuellt med
   `LD_PRELOAD=/data/local/tmp/odji/libodji_loader.so ODJI_DUSS_AUTOSTART=1
   nohup /system/bin/dji_sys …`.
4. Verifiera i `/data/local/tmp/odji/duss-probe.log`:
   `hooked duss_event_handle_one @ …` och `0x510003 from=… len=… payload[…]`.
5. Pulla `/data/local/tmp/odji/duss-0x510003.bin` och parsa:
   `python3 mods/host/duss_link_table.py --raw duss-0x510003.bin`
   (header, `nports`, `sum_bitrate`/`avg_bitrate`, TLV-taggarna
   `0x0100`–`0x0103` med kandidatvärden).
6. Återställ: `kill $(pidof dji_sys); setprop dji.system_service 1`.

### Om dji_sys inte ser meddelandet

Proben hookar **både** `duss_event_handle_one` (mottagning) och
`duss_event_send` (sändning). `dji_network` är sändaren (`wms_start_event`);
om routern inte visar `0x510003` kan man stoppa/starta `dji_network` manuellt
med samma loader + `mod_duss_probe.so` och fånga den **utgående** rapporten
direkt. Det är mer disruptivt (WMS/länken) och ska göras med ägaren närvarande.

Risk: dji_sys är avstängningsorkestratorn — gör detta vid rinnande enhet, inte
under power-off. Ingen `/system`-skrivning; allt är env-only och revertas av
init.
