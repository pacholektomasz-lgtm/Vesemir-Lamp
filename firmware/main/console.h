#pragma once

// Serial command console (same commands as the Arduino version + reboot/wifi).
// Works with the UART console and with the USB-Serial-JTAG console,
// depending on menuconfig -> Component config -> ESP System Settings -> Channel for console output.

namespace console {

void start();
void print_help();
void print_status();

}  // namespace console
