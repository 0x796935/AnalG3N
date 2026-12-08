========================================================================
  OpenDJI — DJI Goggles 3 Permanent Analog FPV Installer (v8.0)
========================================================================

WICHTIG VORAB (Firmware-Stand):
  - Zielgerät: DJI Goggles 3 (e3t_zv902), Firmware 01.00.1600 (10.00.67.17)
  - Falls deine Brille noch auf einer älteren Firmware ist, aktualisiere sie
    bitte ZUERST regulär über "DJI Assistant 2 (Consumer Drones Series)" auf
    Firmware 01.00.1600. (Dieses Paket enthält bewusst KEINE proprietären
    DJI-Firmware-Dateien — kein Risiko durch fremde System-Images.)
  - Der Installer prüft die Firmware-Version automatisch vor dem Rooten (DUML)
    sowie nach dem Rooten (ADB) und stoppt sicher, falls sie abweicht.
  - Wenn bereits eine ältere OpenDJI-Analog-Version installiert ist, führt der
    Installer automatisch ein sauberes Upgrade auf v8.0 durch.

VORAUSSETZUNGEN (einmalig am PC/Mac):
  - macOS:   brew install android-platform-tools libusb
  - Linux:   sudo apt install android-tools-adb libusb-1.0-0 python3-venv
  - Windows: Python 3 + Android Platform-Tools (adb.exe) + libusb-Treiber
  (Das Python-Paket "pyusb" wird beim ersten Start automatisch in .venv
   eingerichtet.)

ONE-CLICK INSTALLATION:
  - macOS:   Doppelklick auf "Install_Analog_FPV.command"
             (falls macOS warnt: Rechtsklick -> Öffnen, oder Terminal: ./install.sh)
  - Linux:   ./install.sh
  - Windows: Doppelklick auf "install.bat"

WAS PASSIERT AUTOMATISCH:
  1. Wartet automatisch auf USB-C / OTG-Verbindung zur DJI Goggles 3.
  2. Liest Modell & Firmware-Version über DUML aus und prüft Kompatibilität.
  3. Aktiviert automatisch die temporäre ADB-Root-Shell (DUML 0x1b / 07 / 60..6f)
     und wartet auf den USB-Reconnect.
  4. Erstellt ein vollständiges Backup von /vendor/lib64/gps.default.so
     (lokal unter backups/ + direkt auf der Brille unter /vendor/odji/ und
     /data/local/tmp/odji_backup/).
  5. Installiert den kompletten v8.0-Stack sauber in /vendor/odji/ (0 Änderungen
     an /system!), testet den Boot-Hook live per dlopen() VOR dem Aktivieren,
     prüft alle MD5-Prüfsummen & SELinux-Labels und startet die Oberfläche live.

BEDIENUNG IN DER BRILLE (kein PC nötig):
  - Beim Einschalten startet die Brille immer zu 100 % im normalen DJI O4 Modus.
  - Analog einschalten:  Status -> Switch Aircraft -> "Analog FPV"
  - Analog-Menü öffnen:  5D-Button drücken (Kanal, Band, QUALITY / FAST B/W / RAW,
                         4:3 / 16:9, Antenne, Gain, Auto-Scan)
  - Zurück zu DJI O4:    Anderes DJI-Flugzeug wählen oder Brille neu starten.

PERFORMANCE (v8.0, gemessen auf DJI Goggles 3):
  - QUALITY COLOR : ~37 FPS PAL / ~44 FPS NTSC (2D-Comb, NEON-Filter, stat. TNR)
  - FAST B/W      : ~43-45 FPS PAL / ~52-55 FPS NTSC (4-Tap Anti-Alias, 0 Aliase)
  - RAW CLR       : ~37 FPS PAL / ~44 FPS NTSC (Rohfarbe ohne Nachbearbeitung)
  - 100 % RX-only (TXDFE-Register im M7-Hook fest gesperrt).

WARTUNG, REINSTALL & NOTFALL-WIEDERHERSTELLUNG:
  Doppelklick auf "Uninstall_Analog_FPV.command" (bzw. ./uninstall.sh oder
  uninstall.bat) öffnet das 4-stufige Wartungs- & Wiederherstellungs-Menü:

    [1] Uninstall (Standard-Deinstallation)
        Entfernt /vendor/odji und stellt Stock /vendor/lib64/gps.default.so
        wieder her. Falls /vendor/odji/uninstall.sh fehlt oder fehlschlägt,
        schaltet der Installer AUTOMATISCH auf Option [3] (Notfall-Backup-Restore)!

    [2] Reinstall / Repair (Sauber neu installieren & reparieren)
        Schreibt alle v8.0-Dateien, SELinux-Labels, Rechte und den Boot-Hook
        komplett neu, löscht alte Crash-Guard-/DISABLED-Dateien und repariert
        bei Bedarf sogar eine beschädigte gps.default.so aus dem Stock-Backup.
        CLI: ./install.sh --reinstall

    [3] Backup-Restore (Notfall-Wiederherstellung — unabhängig von uninstall.sh)
        Stellt Stock /vendor/lib64/gps.default.so über 4 Sicherheitsstufen
        wieder her — selbst wenn /vendor/odji gelöscht oder beschädigt ist:
          Stufe 1: Lokales Backup aus backups/<serial>_<datum>/gps.default.so.stock
                   (oder eigener Pfad via: ./install.sh --restore-backup PFAD)
          Stufe 2: On-Device-Backup (/data/local/tmp/odji_backup/gps.default.so.stock)
          Stufe 3: Backup in /vendor/odji/gps.default.so.stock (oder v7.1-Backup)
          Stufe 4: Exakte 18-Byte-Rückrekonstruktion direkt aus der aktuellen
                   /vendor/lib64/gps.default.so (100 % bit-identisch zum Original!)
        Jede wiederhergestellte Datei wird VOR dem Zurückschreiben live auf der
        Brille per dlopen() + HMI-Check geprüft!
        CLI: ./install.sh --restore-backup [optionaler_pfad]

    [4] Status anzeigen (read-only)
        Zeigt Firmware, RF-Status, Mount-Status, aktive Prozesse & Render-Health.
        CLI: ./install.sh --status

WEITERE NOTFALL-SCHALTER:
  - Sofortiger Kill-Switch (ohne /vendor zu ändern):
      adb shell 'touch /data/local/tmp/odji/DISABLED'
  - Selbstheilender Watchdog: Sollte die gemoddete UI je abstürzen, startet die
    Brille sofort automatisch die originale DJI-UI (kein Schwarzbildschirm).
  - Trockenlauf ohne Änderungen auf der Brille:
      ./install.sh --dry-run  |  ./install.sh --reinstall --dry-run
      ./install.sh --restore-backup --dry-run
