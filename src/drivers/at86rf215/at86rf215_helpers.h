#ifndef AT86RF215_HELPERS_H
#define AT86RF215_HELPERS_H

#include <atmel_start.h>

//   UHF_MISO: PD10
//   UHF_MOSI: PC12
//   UHF_SCK:  PC13
//   UHF_CS: PA16
//   UHF_RST: PC17

#define UHF_CS_LOW()  gpio_set_pin_level(UHF_CS, 0)
#define UHF_CS_HIGH() gpio_set_pin_level(UHF_CS, 1)

#define UHF_RST_LOW()  gpio_set_pin_level(UHF_RST, 0)
#define UHF_RST_HIGH() gpio_set_pin_level(UHF_RST, 1)

#define UHF_SPI_BUF_SIZE (AT86RF215_MAX_PDU + 2)

// FEMODE1 sets external PA + LNA pins high, but we run the LNA control
// to ground. FEMODE0 sets both low, so we set FEMODE0 on RX to avoid
// static buildup during receive (which is most of satellite lifetime)
// kthxbai - alex
#define AT86_FEMODE_RX AT86RF215_RF_FEMODE0
#define AT86_FEMODE_TX AT86RF215_RF_FEMODE1
#define AT86_PADFE_RX  (AT86_FEMODE_RX << 6) // RF09_PADFE register values
#define AT86_PADFE_TX  (AT86_FEMODE_TX << 6)

#endif // AT86RF215_HELPERS_H
