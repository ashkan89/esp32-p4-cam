# Wireless-Tag P4 camera

PlatformIO firmware for the Wireless-Tag WT9932P4-TINY and an OV5647 MIPI CSI camera, as used in the Raspberry Pi 5 MP Camera Module v1.3. One 1280×960 capture pipeline feeds the high-speed USB MJPEG webcam and, with a Wi-Fi coprocessor, the browser. The dashboard downloads JPEG photos and MJPEG AVI recordings. The board's GPIO51 WS2812 can illuminate both in a color chosen on the dashboard.

## WT9932P4C61-TINY

This board uses the `wt9932p4c61-tiny` environment for its ESP32-P4 rev 3.x and onboard ESP32-C61 radio. The J11 microSD uses four-bit SDMMC on slot 0, with CLK/CMD on GPIO43/44 and DAT0–3 on GPIO39–42. The firmware power-cycles the socket through LDO4 at startup, then mounts at up to 40 MHz with a 20 MHz retry. Multi-block writes end with an explicit stop command before the shared controller switches slots. ESP-Hosted starts after the card probe and uses a separate four-bit 40 MHz SDIO link to the C61 on slot 1. The CSI camera profile is OV5647. Check the FPC power and ground pin positions before attaching the camera. [Board pinout](https://wiki.wireless-tag.com/docs/en/WT9932P4C61-TINY/board_features.html) · [Wireless-Tag SDMMC benchmark](https://github.com/Wireless-TAG-Maker/WT_BSP/blob/main/examples/benchmark/sdmmc/README.md)

1. Connect **FUSB** for upload and serial logs. If the port fails to appear, hold **BOOT**, press and release **RESET**, then release **BOOT**.

   ```powershell
   pio run -e wt9932p4c61-tiny
   pio run -e wt9932p4c61-tiny -t upload --upload-port COM5
   pio device monitor --port COM5 --baud 115200
   ```

2. Use the onboard ESP-Hosted firmware supplied by Wireless-Tag. If the C61 is blank or has different firmware, use Wireless-Tag's C61 flashing instructions before uploading the P4 application above. [Wireless-Tag factory and C61 flashing instructions](https://github.com/Wireless-TAG-Maker/WT_BSP/tree/main/examples/wt_factory/wt9932p4c61-tiny)
3. Join the `P4-Camera-XXXX` network using the setup password from the serial log. Open `http://192.168.4.1/` and enter your 2.4 GHz Wi-Fi details. Rejoin your LAN and open the IP shown on the dashboard or serial log.

### Select the HUSB role in the dashboard

| Mode | Operation |
| --- | --- |
| **PC webcam** | Connect HUSB to your PC and select **P4 CSI Camera** in a UVC app. The dashboard can also show live video and take photos. |
| **USB camera input** | Disconnect any PC data cable from HUSB before switching, then attach an MJPEG UVC webcam through a USB host adapter. The dashboard displays the camera and can download or save its frames. The driver selects an advertised MJPEG mode up to 1280×960. Power the board from FUSB and use a powered USB hub if the webcam needs external power. |
| **PC card reader** | Insert the card, choose the mode, then connect HUSB to your PC. The PC gets exclusive, read/write access to the entire card over USB Mass Storage. Eject the drive from the PC before switching or removing the card. CSI live view and browser photo downloads remain available. |

**Apply and restart** saves the selected role and reboots the board. In PC webcam and USB camera input modes, insert a FAT-formatted card to save JPEGs in the card's `PHOTOS` folder. If the firmware started without a card, use **Mount card** after inserting one. To swap a mounted card, power off the board first. If the PC has safely removed a drive without sending a media-eject command, unplug HUSB and reset the board before changing modes. Holding **BOOT** for three seconds and releasing it while the application is running returns to PC webcam mode when the card is available to leave USB storage mode.

## WT9932P4-TINY and WT9932P4X-TINY

- Check the module shield. Use `wt9932p4-tiny` for a shield without an **X** (ESP32-P4 rev 1.x) or `wt9932p4x-tiny` for an **X** (ESP32-P4X rev 3.x). Add `-wifi` for the external-radio build.
- With power disconnected, verify the flexible cable and contact orientation against the board diagram before powering the OV5647. Wireless-Tag calls out a **reversed FPC pin sequence** relative to the traditional Raspberry Pi. Check the mapping at both ends, including 3.3 V and ground. [Board features and connector diagram](https://wiki.wireless-tag.com/docs/en/WT9932P4-TINY/board_features.html)
- The firmware enables the camera with GPIO0 and uses GPIO8/7 for SCCB clock/data. [Wireless-Tag board source](https://github.com/Wireless-TAG-Maker/WT_BSP/blob/main/components/wt_bsp/boards/WT9932P4-TINY/board.c)

### USB webcam

1. Plug the P4 **FUSB** port into the PC with a data cable. Run `pio device list` for the COM port.
2. Build and upload, substituting your environment and port as appropriate.

   ```powershell
   pio run -e wt9932p4-tiny
   pio run -e wt9932p4-tiny -t upload --upload-port COM5
   pio device monitor --port COM5 --baud 115200
   ```

3. Plug the P4 **HUSB** port into the PC with a USB data cable. Choose **P4 CSI Camera** in Windows Camera, OBS, or another UVC app. HUSB is the high-speed OTG connector. Here the ESP32-P4 is the webcam peripheral and the PC is the host. [Wireless-Tag USB webcam guide](https://wiki.wireless-tag.com/docs/en/WT9932P4-TINY/as_uvc_camera.html)

### Wi-Fi dashboard

The WT9932P4-TINY lacks a Wi-Fi radio. This project includes a matching [ESP-Hosted](https://components.espressif.com/components/espressif/esp_hosted/versions/3.1.0) SPI coprocessor project for an **ESP32-C6-DevKitC-1**. Wi-Fi setup, browser video, snapshots, and flash controls use this radio. [Wireless-Tag development guide](https://wiki.wireless-tag.com/docs/en/WT9932P4-TINY/development_guide.html)

1. Flash the C6 by itself over its USB port.

   ```powershell
   pio run -d companion -t upload --upload-port COM6
   ```

2. With power disconnected, wire the boards as shown. Use short wires, 3.3 V logic and a shared ground. For development both boards can take power from their respective USB ports.

   | SPI signal | WT9932P4-TINY | ESP32-C6-DevKitC-1 |
   | --- | --- | --- |
   | MOSI | IO16 | GPIO18 |
   | MISO | IO17 | GPIO19 |
   | SCLK | IO18 | GPIO20 |
   | CS | IO19 | GPIO21 |
   | Handshake | IO20 | GPIO22 |
   | Data ready | IO21 | GPIO23 |
   | Reset, active low | IO22 through a 1 kΩ series resistor | RST (EN) |
   | Ground | GND | GND |

3. Upload the P4 network build over **FUSB**. Use the `wt9932p4x-tiny-wifi` environment for the X-marked module.

   ```powershell
   pio run -e wt9932p4-tiny-wifi -t upload --upload-port COM5
   pio device monitor --port COM5 --baud 115200
   ```

4. Join the `P4-Camera-XXXX` setup network using the password printed in the P4 serial log. Open `http://192.168.4.1/` and enter your 2.4 GHz network's SSID and password. The board saves credentials after DHCP succeeds and prints the dashboard IP. Switch your computer or phone back to the same Wi-Fi and open that IP. The setup network shuts down shortly after a successful connection and returns if the board cannot join.
5. Open **Camera light**, enable **Use LED for photos and recordings**, choose a color, and click **Save flash settings**. The board's RGB LED flashes for a photo and stays on during a dashboard recording. The setting is saved across restarts. The Raspberry Pi camera module's own activity LED uses a separate connector signal. [Raspberry Pi CSI connector pinout](https://www.raspberrypi.com/documentation/accessories/camera.html#camera-connector-pinout-15-pin)

### Record from the dashboard

With the CSI camera active, click **Record video**, then **Stop and download**. The browser saves a silent 1280×960 MJPEG AVI clip. A clip ends automatically at 60 seconds or 64 MiB of captured JPEG data. PC webcam apps manage their own recordings.

The dashboard uses local HTTP on port 80 and a single browser MJPEG stream on port 81. Use a trusted local Wi-Fi network. The dashboard and video are accessible to other devices that can reach those ports.

[Raspberry Pi camera hardware](https://www.raspberrypi.com/documentation/accessories/camera.html) · [ESP32-C6-DevKitC-1 pinout](https://docs.espressif.com/projects/esp-dev-kits/en/latest/esp32c6/esp32-c6-devkitc-1/user_guide.html#header-block)
