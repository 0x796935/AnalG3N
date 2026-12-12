/* tg_contract.h - AnalG3N: the device paths tinkerglass generates from contract/device.json (Goggles 3), for the
 * ported radio files (load.c, radio.c). Values as in tinkerglass contract/device.json at commit 6e9e780. */
#ifndef TG_CONTRACT_H
#define TG_CONTRACT_H
#define TG_PATH_RADIO_RESET          "/sys/class/gpio/gpio0/value"
#define TG_PATH_RADIO_POWER_1        "/sys/class/gpio/gpio96/value"
#define TG_PATH_RADIO_POWER_2        "/sys/class/gpio/gpio99/value"
#define TG_PATH_RADIO_CONSOLE        "/dev/ttyS1"
#define TG_PATH_RADIO_FIRMWARE       "/vendor/modem_firmware/sparrow2"
#define TG_PATH_RADIO_FIRMWARE_SET   "/vendor/modem_firmware/sparrow2/za530_pro"
#define TG_PATH_RADIO_CALIBRATION    "/cali/sdr/nvram"
#define TG_PATH_USB_SYSFS            "/sys/bus/usb/devices"
#define TG_PATH_USB_NODES            "/dev/bus/usb"
#endif
