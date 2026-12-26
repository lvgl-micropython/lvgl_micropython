// Copyright (c) 2024 - 2025 Kevin G. Schlosser

#ifndef _SPI_BUS_H_
    #define _SPI_BUS_H_

    // local includes
    #include "modlcd_bus.h"
    #include "mphalport.h"

    // micropython includes
    #include "py/objarray.h"
    #include "py/obj.h"

    typedef struct _mp_lcd_spi_bus_obj_t mp_lcd_spi_bus_obj_t;

    #ifdef MP_PORT_UNIX
        struct _mp_lcd_spi_bus_obj_t {
            mp_obj_base_t base;

            mp_obj_t callback;

            void *buf1;
            void *buf2;
            uint32_t buffer_flags;

            bool trans_done;
            bool rgb565_byte_swap;

            lcd_panel_io_t panel_io_handle;
            void *panel_io_config;

            void *bus_handle;

            void (*send_cmd)(mp_lcd_spi_bus_obj_t *self, int lcd_cmd);
            void (*send_param)(mp_lcd_spi_bus_obj_t *self, void *param, size_t param_size);
        };

    #else
        #include "../../../micropy_updates/common/mp_spi_common.h"

        typedef struct _lcd_panel_io_spi_config_t {
            mp_obj_t cs_gpio;
            mp_hal_pin_obj_t dc_gpio;
            void (*spi_transfer)(mp_obj_base_t *obj, size_t len, const uint8_t *src, uint8_t *dest);
            struct {
                unsigned int dc_low_on_data: 1;
                unsigned int lsb_first: 1;
                unsigned int cs_high_active: 1;
            } flags;
        } lcd_panel_io_spi_config_t;

        struct _mp_lcd_spi_bus_obj_t {
            mp_obj_base_t base;

            mp_obj_t callback;

            void *buf1;
            void *buf2;
            uint32_t buffer_flags;

            bool trans_done;
            bool rgb565_byte_swap;

            lcd_panel_io_t panel_io_handle;
            lcd_panel_io_spi_config_t panel_io_config;

            mp_obj_base_t *bus_handle;

            void (*send_cmd)(mp_lcd_spi_bus_obj_t *self, int lcd_cmd);
            void (*send_param)(mp_lcd_spi_bus_obj_t *self, void *param, size_t param_size);

            int host;
            mp_machine_hw_spi_bus_obj_t *spi_bus;
            uint8_t spi_mode;
            uint8_t firstbit;
            uint32_t freq;
        };

    #endif

    extern const mp_obj_type_t mp_lcd_spi_bus_type;
#endif /* _SPI_BUS_H_ */
