/**
 * display_driver.c
 *
 * Driver for the SSD1362 OLED controller within a Midas Displays MDOB256064D1Y-YS display.
 *
 * Created: February 29, 2024
 * Authors: Tanish Makadia, Ignacio Blancas Rodriguez, Aidan Wang, Siddharta Laloux
 */

#include "display_driver.h"

#include "globals.h"

#include "image_buffer_PVDX.h"
#include "os_delay.h"

// SPI clock to the SSD1362 (10 MHz at most: 100 ns clock cycle, SSD1362 datasheet table 12-4). Atmel Start leaves
// SERCOM1 at 50 kHz, at which one frame (DISPLAY_BUFFER_SIZE, 8 KB) takes 1.3 s: soak 20261213T200959Z's display task
// spent 10 s setting up and showing the stored image without a watchdog check-in, and the watchdog reset the board
#define DISPLAY_SPI_HZ 3000000u
_Static_assert(CONF_GCLK_SERCOM1_CORE_FREQUENCY % (2 * DISPLAY_SPI_HZ) == 0, "DISPLAY_SPI_HZ must divide the SERCOM1 clock");

// Buffer for SPI command transactions. The display is write-only, so nothing is received (the HAL discards
// MISO when rxbuf is NULL), and display_update() sends display_buffer directly instead of copying it here.
uint8_t spi_tx_buffer[DISPLAY_SPI_CMD_BUFFER_SIZE] = {0x00};
struct spi_xfer xfer = {.rxbuf = NULL, .txbuf = spi_tx_buffer, .size = 0};

// Buffer for the display
color_t display_buffer[DISPLAY_BUFFER_SIZE] = {0x00};

/**
 * \fn spi_transfer
 *
 * \brief Performs an SPI transfer to the display
 *
 * \param data whether the data in the `spi_xfer` data (true) or commands (false)
 *
 * \returns `status_t`, whether the transfer operation was successful
 *
 * \warning returns `ERROR_SPI_TRANSFER_FAILED` if transfer unsuccessful
 */
status_t spi_transfer(bool data) {
    if (data) {
        DC_HIGH();
    } else {
        DC_LOW(); // set D/C# pin low to indicate that sent bytes are commands (not data)
    }
    CS_LOW(); // select the display for SPI communication

    int32_t response = spi_m_sync_transfer(&SPI_DISPLAY, &xfer);

    CS_HIGH(); // deselect the display for SPI communication

    if (response != (int32_t)xfer.size) {
        return ERROR_SPI_TRANSFER_FAILED;
    }

    return SUCCESS;
}

/**
 * \fn display_set_window()
 *
 * \brief Set the display window to cover the entire screen
 *
 * \returns `status_t`, whether the transfer operation was successful
 */
status_t display_set_window(void) {
    xfer.size = 3;
    spi_tx_buffer[0] = SSD1362_CMD_3B_SETCOLUMN;
    spi_tx_buffer[1] = SSD_1362_COL_START;
    spi_tx_buffer[2] = SSD_1362_COL_END;

    ret_err_status(spi_transfer(false), "display: spi_transfer(false) failed\n");

    xfer.size = 3;
    spi_tx_buffer[0] = SSD1362_CMD_3B_SETROW;
    spi_tx_buffer[1] = SSD_1362_ROW_START;
    spi_tx_buffer[2] = SSD_1362_ROW_END;

    ret_err_status(spi_transfer(false), "display: spi_transfer(false) failed\n");

    return SUCCESS;
}

/**
 * \fn display_set_buffer_pixel
 *
 * \brief Set a specific pixel in the display buffer to a given `color_t`. To
 *        actually update the display, call display_update()
 *
 * \param x the x-coordinate of the pixel
 * \param y the y-coordinate of the pixel
 * \param color the color to set the pixel to
 *
 * \returns `status_t`, whether the operation was successful
 */
status_t display_set_buffer_pixel(point_t x, point_t y, color_t color) {
    // bounds checking
    if (x >= SSD1362_WIDTH || y >= SSD1362_HEIGHT) {
        return ERROR_SANITY_CHECK_FAILED;
    }

    // update the display buffer
    uint16_t index = (y * (SSD1362_WIDTH / 2)) + (x / 2);

    if (x % 2 == 0) {
        display_buffer[index] |= (color << 4); // set the upper 4 bits of the byte
    } else {
        display_buffer[index] |= (color & 0x0F); // set the lower 4 bits of the byte
    }

    return SUCCESS;
}

/**
 * \fn display_set_buffer
 *
 * \brief Set the entire display buffer to the contents of the input buffer. To
 *        actually update the display, call display_update()
 *
 * \param p_buffer the display buffer to be set
 *
 */
void display_set_buffer(const color_t *const p_buffer) {
    for (uint16_t i = 0; i < (SSD1362_WIDTH / 2) * SSD1362_HEIGHT; i++) {
        display_buffer[i] = p_buffer[i];
    }
}

/**
 * \fn display_clear_buffer
 *
 * \brief Clear the display buffer. To actually update the display,
 *        call display_update()
 */
void display_clear_buffer(void) {
    for (uint16_t i = 0; i < (SSD1362_WIDTH / 2) * SSD1362_HEIGHT; i++) {
        display_buffer[i] = 0x00;
    }
}

/**
 * \fn display_update
 *
 * \brief Update the display with the contents of the display buffer
 *
 * \returns `status_t`, whether the operation was successful
 */
status_t display_update(void) {
    // set the display window to the entire display
    ret_err_status(display_set_window(), "display: set_window failed\n");

    // write the display buffer to the display, pointing the transfer at it directly to avoid an 8 KB copy
    xfer.txbuf = display_buffer;
    xfer.size = DISPLAY_BUFFER_SIZE;
    status_t status = spi_transfer(true);
    xfer.txbuf = spi_tx_buffer; // restore before returning, since every command transfer writes into spi_tx_buffer

    ret_err_status(status, "display: spi_transer(true) failed\n");

    return SUCCESS;
}

/**
 * \brief Put the display to sleep without clearing its image memory.
 *
 * The display remains off until it is reinitialized.
 */
status_t display_off(void) {
    xfer.size = 1;
    spi_tx_buffer[0] = SSD1362_CMD_1B_DISPLAYOFF;
    ret_err_status(spi_transfer(false), "display: could not turn display off\n");

    return SUCCESS;
}

/**
 * \fn init_display_hardware
 *
 * \brief Initializes the display hardware
 *
 * \returns `status_t`, whether the operation was successful
 */
status_t init_display_hardware(void) {
    // spi_m_sync_set_baudrate() takes the BAUD register value, not a frequency (SAMD51 datasheet 35.6.2.3), and only
    // while the SPI is disabled
    spi_m_sync_disable(&SPI_DISPLAY);
    spi_m_sync_set_baudrate(&SPI_DISPLAY, CONF_GCLK_SERCOM1_CORE_FREQUENCY / (2 * DISPLAY_SPI_HZ) - 1);
    spi_m_sync_enable(&SPI_DISPLAY); // if you forget this line, this function returns -20

    // Reset the display by setting RST to low (it should be high during normal operation)
    // SSD1362 requires: >=1ms before asserting reset, >=100us reset pulse, >=50ms before first command
    RST_HIGH();
    os_delay_ms(1);
    RST_LOW();
    os_delay_ms(1); // >=100us reset pulse
    RST_HIGH();
    os_delay_ms(RESET_WAIT_INTERVAL); // >=50ms before first command

    // Unlock command lock (just in case)
    xfer.size = 2;
    spi_tx_buffer[0] = SSD1362_CMD_2B_COMMANDLOCK;
    spi_tx_buffer[1] = SSD_1362_ARG_COMMANDLOCK_UNLOCK;

    ret_err_status(spi_transfer(false), "display hardware init: could not unlock command lock\n");

    // Put display to sleep
    ret_err_status(display_off(), "display hardware init: could not put display to sleep\n");

    // Set active display window to the entire display
    ret_err_status(display_set_window(), "display hardware init: could not set active window to whole display\n");

    // Set contrast
    xfer.size = 2;
    spi_tx_buffer[0] = SSD1362_CMD_2B_CONTRASTMASTER;
    spi_tx_buffer[1] = SSD1362_CONTRAST_STEP;
    ret_err_status(spi_transfer(false), "display hardware init: could not set contrast\n");

    // Set remap
    xfer.size = 2;
    spi_tx_buffer[0] = SSD1362_CMD_2B_SETREMAP;
    spi_tx_buffer[1] = SSD1362_REMAP_VALUE;
    ret_err_status(spi_transfer(false), "display hardware init: could not set remap\n");

    // Set display start line
    xfer.size = 2;
    spi_tx_buffer[0] = SSD1362_CMD_2B_STARTLINE;
    spi_tx_buffer[1] = 0x00;
    ret_err_status(spi_transfer(false), "display hardware init: could not set display start line\n");

    // Set display offset
    xfer.size = 2;
    spi_tx_buffer[0] = SSD1362_CMD_DISPLAYOFFSET;
    spi_tx_buffer[1] = 0x00;
    ret_err_status(spi_transfer(false), "display hardware init: could not set display offset\n");

    // Set display mode (normal, not all-on/all-off/inverted)
    xfer.size = 1;
    spi_tx_buffer[0] = SSD1362_CMD_1B_NORMALDISPLAY;
    ret_err_status(spi_transfer(false), "display hardware init: could not set display mode\n");

    // Set multiplex ratio
    xfer.size = 2;
    spi_tx_buffer[0] = SSD1362_CMD_2B_MULTIPLEX_RATIO;
    spi_tx_buffer[1] = SSD1362_MUX_RATIO;
    ret_err_status(spi_transfer(false), "display hardware init: could not set multiplex ratio\n");

    // Set VDD
    xfer.size = 2;
    spi_tx_buffer[0] = SSD1362_CMD_2B_SET_VDD;
    spi_tx_buffer[1] = SSD_1362_ARG_VDD_ON;
    ret_err_status(spi_transfer(false), "display hardware init: could not set VDD\n");

    // Set IREF
    xfer.size = 2;
    spi_tx_buffer[0] = SSD1362_CMD_2B_IREF_SELECTION;
    spi_tx_buffer[1] = SSD_1362_ARG_IREF_INTERNAL;
    ret_err_status(spi_transfer(false), "display hardware init: could not set IREF\n");

    // Set phase length
    xfer.size = 2;
    spi_tx_buffer[0] = SSD1362_CMD_2B_PHASE_LENGTH;
    spi_tx_buffer[1] = SSD_1362_PHASE_1_2_LENGTHS;
    ret_err_status(spi_transfer(false), "display hardware init: could not set phase length\n");

    // Set display clock divider
    xfer.size = 2;
    spi_tx_buffer[0] = SSD1362_CMD_2B_CLOCKDIV;
    spi_tx_buffer[1] = SSD1362_CLOCK_DIVIDER_VALUE;
    ret_err_status(spi_transfer(false), "display hardware init: could not set display clock divider\n");

    // Set pre-charge 2 period
    xfer.size = 2;
    spi_tx_buffer[0] = SSD1362_CMD_2B_PRECHARGE2;
    spi_tx_buffer[1] = SSD1362_PRECHARGE_2_TIME;
    ret_err_status(spi_transfer(false), "display hardware init: could not set pre-charge 2 periods\n");

    // Set linear LUT
    xfer.size = 1;
    spi_tx_buffer[0] = SSD1362_CMD_1B_USELINEARLUT;
    ret_err_status(spi_transfer(false), "display hardware init: could not set linear LUT\n");

    // Set pre-charge voltage level to 0.5 * Vcc
    xfer.size = 2;
    spi_tx_buffer[0] = SSD1362_CMD_2B_PRECHARGELEVEL;
    spi_tx_buffer[1] = SSD1362_PRECHARGE_VOLTAGE_RATIO;
    ret_err_status(spi_transfer(false), "display hardware init: could not set pre-charge voltage\n");

    // Set pre-charge capacitor
    xfer.size = 2;
    spi_tx_buffer[0] = SSD1362_CMD_2B_PRECHARGE_CAPACITOR;
    spi_tx_buffer[1] = SSD1362_PRECHARGE_CAPACITOR;
    ret_err_status(spi_transfer(false), "display hardware init: could not set pre-charge capacitor\n");

    // Set COM deselect voltage
    xfer.size = 2;
    spi_tx_buffer[0] = SSD1362_CMD_2B_COM_DESELECT_VOLTAGE;
    spi_tx_buffer[1] = SSD1362_DESELECT_VOLTAGE_RATIO;
    ret_err_status(spi_transfer(false), "display hardware init: could not set COM deselect voltage\n");

    // Turn the display on!
    xfer.size = 1;
    spi_tx_buffer[0] = SSD1362_CMD_1B_DISPLAYON;
    ret_err_status(spi_transfer(false), "display hardware init: could not turn display on\n");

    // Show the PVDX logo straight away, so a working display is visible at init
    display_set_buffer((const color_t *)IMAGE_BUFFER_PVDX);

    // Trigger an update so the buffer is actually displayed
    ret_err_status(display_update(), "display: Update failed\n");

    return SUCCESS;
}
