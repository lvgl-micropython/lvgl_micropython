// Copyright (c) 2020-2021 Damien P. George
// Copyright (c) 2024 - 2025 Kevin G. Schlosser

#include <string.h>
#include "py/runtime.h"
#include "py/mphal.h"
#include "py/mperrno.h"
#include "py/gc.h"
#include "extmod/modmachine.h"

#include "../../../../micropy_updates/common/mp_spi_common.h"
#include "hardware/spi.h"
#include "hardware/dma.h"
#include "hardware/gpio.h"

#define SPI_UNUSED(x) ((void)(x))

#define RP2_HW_SPI_COUNT        (2)
#define RP2_HW_SPI_MAX_DEVICES  (8)
#define DEFAULT_SPI_BAUDRATE    (1000000)
#define DEFAULT_SPI_POLARITY    (0)
#define DEFAULT_SPI_PHASE       (0)
#define DEFAULT_SPI_BITS        (8)

#ifdef MICROPY_HW_SPI_NO_DEFAULT_PINS
#define MICROPY_HW_SPI0_SCK     (-1)
#define MICROPY_HW_SPI0_MOSI    (-1)
#define MICROPY_HW_SPI0_MISO    (-1)
#define MICROPY_HW_SPI1_SCK     (-1)
#define MICROPY_HW_SPI1_MOSI    (-1)
#define MICROPY_HW_SPI1_MISO    (-1)
#else

#ifndef MICROPY_HW_SPI0_SCK
#if PICO_DEFAULT_SPI == 0
#define MICROPY_HW_SPI0_SCK     (PICO_DEFAULT_SPI_SCK_PIN)
#define MICROPY_HW_SPI0_MOSI    (PICO_DEFAULT_SPI_TX_PIN)
#define MICROPY_HW_SPI0_MISO    (PICO_DEFAULT_SPI_RX_PIN)
#else
#define MICROPY_HW_SPI0_SCK     (6)
#define MICROPY_HW_SPI0_MOSI    (7)
#define MICROPY_HW_SPI0_MISO    (4)
#endif
#endif

#ifndef MICROPY_HW_SPI1_SCK
#if PICO_DEFAULT_SPI == 1
#define MICROPY_HW_SPI1_SCK     (PICO_DEFAULT_SPI_SCK_PIN)
#define MICROPY_HW_SPI1_MOSI    (PICO_DEFAULT_SPI_TX_PIN)
#define MICROPY_HW_SPI1_MISO    (PICO_DEFAULT_SPI_RX_PIN)
#else
#define MICROPY_HW_SPI1_SCK     (10)
#define MICROPY_HW_SPI1_MOSI    (11)
#define MICROPY_HW_SPI1_MISO    (8)
#endif
#endif

#endif

// SPI0 can be GP{0..7,16..23}, SPI1 can be GP{8..15,24..29}.
#define IS_VALID_PERIPH(spi, pin)   ((((pin) & 8) >> 3) == (spi))
// GP{2,6,10,14,...}
#define IS_VALID_SCK(spi, pin)      ((pin) >= 0 && ((pin) & 3) == 2 && IS_VALID_PERIPH(spi, pin))
// GP{3,7,11,15,...}
#define IS_VALID_MOSI(spi, pin)     ((pin) >= 0 && ((pin) & 3) == 3 && IS_VALID_PERIPH(spi, pin))
// GP{0,4,8,12,...}
#define IS_VALID_MISO(spi, pin)     ((pin) >= 0 && ((pin) & 3) == 0 && IS_VALID_PERIPH(spi, pin))

// Static bus objects and fixed device slot tables: zero GC heap corruption across soft resets.
static mp_machine_hw_spi_bus_obj_t rp2_spi_bus_objs[RP2_HW_SPI_COUNT];
static mp_machine_hw_spi_device_obj_t *rp2_spi_dev_slots[RP2_HW_SPI_COUNT][RP2_HW_SPI_MAX_DEVICES];

static void machine_hw_spi_bus_deinit_internal(mp_machine_hw_spi_bus_obj_t *self);

static int parse_optional_pin(mp_obj_t obj) {
    if (obj == mp_const_none || obj == MP_OBJ_NULL) {
        return -1;
    }
    if (mp_obj_is_int(obj)) {
        int pin = (int)mp_obj_get_int(obj);
        return pin < 0 ? -1 : pin;
    }
    return (int)mp_hal_get_pin_obj(obj);
}

static bool is_live_spi_device(mp_machine_hw_spi_bus_obj_t *bus, mp_machine_hw_spi_device_obj_t *dev) {
    if (dev == NULL) {
        return false;
    }
    if (gc_nbytes(dev) < sizeof(mp_machine_hw_spi_device_obj_t)) {
        return false;
    }
    return dev->base.type == &mp_machine_hw_spi_device_type && dev->spi_bus == bus && dev->active;
}

static void rp2_spi_bus_prune_stale_devices(mp_machine_hw_spi_bus_obj_t *bus) {
    if (bus == NULL || bus->devices == NULL || bus->device_count == 0) {
        return;
    }

    uint8_t kept = 0;
    for (uint8_t i = 0; i < bus->device_count && i < RP2_HW_SPI_MAX_DEVICES; i++) {
        mp_machine_hw_spi_device_obj_t *dev = bus->devices[i];
        if (is_live_spi_device(bus, dev)) {
            bus->devices[kept++] = dev;
        }
    }
    for (uint8_t i = kept; i < RP2_HW_SPI_MAX_DEVICES; i++) {
        bus->devices[i] = NULL;
    }

    bool had_devices = bus->device_count > 0;
    bus->device_count = kept;

    // If all previous devices vanished (e.g. after soft reboot), reset the hardware bus cleanly.
    if (had_devices && kept == 0) {
        machine_hw_spi_bus_deinit_internal(bus);
    }
}

void mp_machine_hw_spi_bus_deinit_all(void) {
    for (int i = 0; i < RP2_HW_SPI_COUNT; i++) {
        if (rp2_spi_bus_objs[i].base.type != NULL) {
            machine_hw_spi_bus_deinit_internal(&rp2_spi_bus_objs[i]);
        }
    }
}

void mp_machine_hw_spi_bus_add_device(mp_machine_hw_spi_device_obj_t *device) {
    mp_machine_hw_spi_bus_obj_t *bus = device->spi_bus;
    rp2_spi_bus_prune_stale_devices(bus);

    if (bus->device_count >= RP2_HW_SPI_MAX_DEVICES) {
        mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("no free SPI device slots"));
    }

    bus->devices[bus->device_count++] = device;
}

void mp_machine_hw_spi_bus_remove_device(mp_machine_hw_spi_device_obj_t *device) {
    mp_machine_hw_spi_bus_obj_t *bus = device->spi_bus;
    if (bus == NULL || bus->device_count == 0 || bus->devices == NULL) {
        return;
    }

    uint8_t i;
    for (i = 0; i < bus->device_count; i++) {
        if (bus->devices[i] == device) {
            break;
        }
    }
    if (i == bus->device_count) {
        return;
    }

    for (; i < bus->device_count - 1; i++) {
        bus->devices[i] = bus->devices[i + 1];
    }
    bus->device_count--;
    bus->devices[bus->device_count] = NULL;

    if (bus->device_count == 0 && bus->deinit != NULL) {
        bus->deinit(bus);
    }
}

static void machine_hw_spi_device_deinit_callback(mp_machine_hw_spi_device_obj_t *self) {
    if (!self->active) {
        return;
    }

    int cs = parse_optional_pin(self->cs);
    if (cs >= 0) {
        mp_hal_pin_write((mp_hal_pin_obj_t)cs, 1);
        gpio_set_function((uint)cs, GPIO_FUNC_NULL);
    }
}

static void machine_hw_spi_device_deinit_internal(mp_machine_hw_spi_device_obj_t *self) {
    if (!self->active) {
        return;
    }

    if (self->deinit != NULL) {
        self->deinit(self);
    }

    self->active = false;
    mp_machine_hw_spi_bus_remove_device(self);
}

static void machine_hw_spi_device_deinit(mp_obj_base_t *self_in) {
    mp_machine_hw_spi_device_obj_t *self = (mp_machine_hw_spi_device_obj_t *)self_in;
    machine_hw_spi_device_deinit_internal(self);
}

static void machine_hw_spi_bus_deinit_internal(mp_machine_hw_spi_bus_obj_t *self) {
    if (self->devices != NULL && self->device_count > 0) {
        for (uint8_t i = 0; i < self->device_count && i < RP2_HW_SPI_MAX_DEVICES; i++) {
            mp_machine_hw_spi_device_obj_t *dev = self->devices[i];
            if (is_live_spi_device(self, dev)) {
                if (dev->deinit != NULL) {
                    dev->deinit(dev);
                }
                dev->active = false;
            }
            self->devices[i] = NULL;
        }
        self->device_count = 0;
    }

    if (self->state != MP_SPI_STATE_STOPPED) {
        spi_inst_t *spi_inst = (spi_inst_t *)self->user_data;
        spi_deinit(spi_inst);

        int sck = parse_optional_pin(self->sck);
        int mosi = parse_optional_pin(self->data0);
        int miso = parse_optional_pin(self->data1);

        if (sck >= 0) {
            gpio_set_function((uint)sck, GPIO_FUNC_NULL);
        }
        if (mosi >= 0) {
            gpio_set_function((uint)mosi, GPIO_FUNC_NULL);
        }
        if (miso >= 0) {
            gpio_set_function((uint)miso, GPIO_FUNC_NULL);
        }

        self->state = MP_SPI_STATE_STOPPED;
    }
}

static mp_obj_t machine_hw_spi_bus_deinit(mp_obj_t self_in) {
    mp_machine_hw_spi_bus_obj_t *self = MP_OBJ_TO_PTR(self_in);
    machine_hw_spi_bus_deinit_internal(self);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(machine_hw_spi_bus_deinit_obj, machine_hw_spi_bus_deinit);

void mp_machine_hw_spi_bus_initilize(mp_machine_hw_spi_bus_obj_t *bus) {
    if (bus->state != MP_SPI_STATE_STOPPED) {
        return;
    }

    int sck = parse_optional_pin(bus->sck);
    int mosi = parse_optional_pin(bus->data0);
    int miso = parse_optional_pin(bus->data1);

    if (!IS_VALID_SCK(bus->host, sck)) {
        mp_raise_ValueError(MP_ERROR_TEXT("bad SCK pin"));
    }
    if (mosi >= 0 && !IS_VALID_MOSI(bus->host, mosi)) {
        mp_raise_ValueError(MP_ERROR_TEXT("bad MOSI pin"));
    }
    if (miso >= 0 && !IS_VALID_MISO(bus->host, miso)) {
        mp_raise_ValueError(MP_ERROR_TEXT("bad MISO pin"));
    }

    spi_inst_t *spi_inst = (spi_inst_t *)bus->user_data;
    spi_init(spi_inst, DEFAULT_SPI_BAUDRATE);

    gpio_set_function((uint)sck, GPIO_FUNC_SPI);
    if (mosi >= 0) {
        gpio_set_function((uint)mosi, GPIO_FUNC_SPI);
    }
    if (miso >= 0) {
        gpio_set_function((uint)miso, GPIO_FUNC_SPI);
    }

    bus->state = MP_SPI_STATE_STARTED;
}

static mp_obj_t machine_hw_spi_bus_make_new(const mp_obj_type_t *type, size_t n_args, size_t n_kw, const mp_obj_t *all_args) {
    SPI_UNUSED(type);

    enum { ARG_host, ARG_sck, ARG_mosi, ARG_miso, ARG_dual_pins, ARG_quad_pins, ARG_octal_pins };
    static const mp_arg_t allowed_args[] = {
        { MP_QSTR_host,       MP_ARG_KW_ONLY | MP_ARG_REQUIRED | MP_ARG_INT },
        { MP_QSTR_sck,        MP_ARG_KW_ONLY | MP_ARG_OBJ, { .u_obj = mp_const_none } },
        { MP_QSTR_mosi,       MP_ARG_KW_ONLY | MP_ARG_OBJ, { .u_obj = mp_const_none } },
        { MP_QSTR_miso,       MP_ARG_KW_ONLY | MP_ARG_OBJ, { .u_obj = mp_const_none } },
        { MP_QSTR_dual_pins,  MP_ARG_KW_ONLY | MP_ARG_OBJ, { .u_obj = mp_const_none } },
        { MP_QSTR_quad_pins,  MP_ARG_KW_ONLY | MP_ARG_OBJ, { .u_obj = mp_const_none } },
        { MP_QSTR_octal_pins, MP_ARG_KW_ONLY | MP_ARG_OBJ, { .u_obj = mp_const_none } },
    };

    mp_arg_val_t args[MP_ARRAY_SIZE(allowed_args)];
    mp_arg_parse_all_kw_array(n_args, n_kw, all_args, MP_ARRAY_SIZE(allowed_args), allowed_args, args);

    int host = (int)args[ARG_host].u_int;
    if (host < 0 || host >= RP2_HW_SPI_COUNT) {
        mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("SPI(%d) doesn't exist"), host);
    }

    if (args[ARG_dual_pins].u_obj != mp_const_none ||
        args[ARG_quad_pins].u_obj != mp_const_none ||
        args[ARG_octal_pins].u_obj != mp_const_none) {
        mp_raise_NotImplementedError(MP_ERROR_TEXT("RP2 SPI does not support dual/quad/octal pins"));
    }

    int sck = parse_optional_pin(args[ARG_sck].u_obj);
    int data0 = parse_optional_pin(args[ARG_mosi].u_obj);
    int data1 = parse_optional_pin(args[ARG_miso].u_obj);

    // Only apply board default pins when the caller omitted all pins.
    // If sck/mosi are explicitly given without miso (e.g. TX-only ST7789),
    // keep miso = -1 so we never hijack a GPIO used as DC/CS/RST.
    if (sck < 0 && data0 < 0 && data1 < 0) {
        if (host == 0) {
            sck = MICROPY_HW_SPI0_SCK;
            data0 = MICROPY_HW_SPI0_MOSI;
            data1 = MICROPY_HW_SPI0_MISO;
        } else {
            sck = MICROPY_HW_SPI1_SCK;
            data0 = MICROPY_HW_SPI1_MOSI;
            data1 = MICROPY_HW_SPI1_MISO;
        }
    }

    if (!IS_VALID_SCK(host, sck)) {
        mp_raise_ValueError(MP_ERROR_TEXT("bad SCK pin"));
    }
    if (data0 >= 0 && !IS_VALID_MOSI(host, data0)) {
        mp_raise_ValueError(MP_ERROR_TEXT("bad MOSI pin"));
    }
    if (data1 >= 0 && !IS_VALID_MISO(host, data1)) {
        mp_raise_ValueError(MP_ERROR_TEXT("bad MISO pin"));
    }

    mp_machine_hw_spi_bus_obj_t *self = &rp2_spi_bus_objs[host];
    bool reconfigure = false;

    if (self->base.type == NULL) {
        reconfigure = true;
        memset(self, 0, sizeof(mp_machine_hw_spi_bus_obj_t));
        memset(rp2_spi_dev_slots[host], 0, sizeof(rp2_spi_dev_slots[host]));
        self->base.type = &mp_machine_hw_spi_bus_type;
        self->host = (uint8_t)host;
        self->device_count = 0;
        self->devices = rp2_spi_dev_slots[host];
        self->state = MP_SPI_STATE_STOPPED;
        self->user_data = (host == 0) ? (const void *)spi0 : (const void *)spi1;
        self->deinit = &machine_hw_spi_bus_deinit_internal;
    } else {
        rp2_spi_bus_prune_stale_devices(self);
        if (parse_optional_pin(self->sck) != sck) reconfigure = true;
        if (parse_optional_pin(self->data0) != data0) reconfigure = true;
        if (parse_optional_pin(self->data1) != data1) reconfigure = true;
    }

    if (reconfigure) {
        if (self->device_count > 0) {
            mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("SPI(%d) has active devices, unable to change pins"), host);
        }

        self->sck = mp_obj_new_int(sck);
        self->data0 = mp_obj_new_int(data0);
        self->data1 = mp_obj_new_int(data1);
        self->data2 = mp_obj_new_int(-1);
        self->data3 = mp_obj_new_int(-1);
        self->data4 = mp_obj_new_int(-1);
        self->data5 = mp_obj_new_int(-1);
        self->data6 = mp_obj_new_int(-1);
        self->data7 = mp_obj_new_int(-1);
        self->dual = false;
        self->quad = false;
        self->octal = false;
    }

    return MP_OBJ_FROM_PTR(self);
}

static mp_obj_t machine_hw_spi_device_make_new(const mp_obj_type_t *type, size_t n_args, size_t n_kw, const mp_obj_t *all_args) {
    SPI_UNUSED(type);

    enum { ARG_spi_bus, ARG_freq, ARG_cs, ARG_polarity, ARG_phase, ARG_bits, ARG_firstbit, ARG_dual, ARG_quad, ARG_octal };
    static const mp_arg_t allowed_args[] = {
        { MP_QSTR_spi_bus,  MP_ARG_KW_ONLY | MP_ARG_REQUIRED | MP_ARG_OBJ },
        { MP_QSTR_freq,     MP_ARG_KW_ONLY | MP_ARG_REQUIRED | MP_ARG_INT },
        { MP_QSTR_cs,       MP_ARG_KW_ONLY | MP_ARG_OBJ,  { .u_obj = mp_const_none } },
        { MP_QSTR_polarity, MP_ARG_KW_ONLY | MP_ARG_INT,  { .u_int = DEFAULT_SPI_POLARITY } },
        { MP_QSTR_phase,    MP_ARG_KW_ONLY | MP_ARG_INT,  { .u_int = DEFAULT_SPI_PHASE } },
        { MP_QSTR_bits,     MP_ARG_KW_ONLY | MP_ARG_INT,  { .u_int = DEFAULT_SPI_BITS } },
        { MP_QSTR_firstbit, MP_ARG_KW_ONLY | MP_ARG_INT,  { .u_int = MICROPY_PY_MACHINE_SPI_MSB } },
        { MP_QSTR_dual,     MP_ARG_KW_ONLY | MP_ARG_BOOL, { .u_bool = false } },
        { MP_QSTR_quad,     MP_ARG_KW_ONLY | MP_ARG_BOOL, { .u_bool = false } },
        { MP_QSTR_octal,    MP_ARG_KW_ONLY | MP_ARG_BOOL, { .u_bool = false } },
    };

    mp_arg_val_t args[MP_ARRAY_SIZE(allowed_args)];
    mp_arg_parse_all_kw_array(n_args, n_kw, all_args, MP_ARRAY_SIZE(allowed_args), allowed_args, args);

    if (mp_obj_get_type(args[ARG_spi_bus].u_obj) != &mp_machine_hw_spi_bus_type) {
        mp_raise_TypeError(MP_ERROR_TEXT("expecting a machine.SPI.Bus object"));
    }

    uint8_t firstbit = (uint8_t)args[ARG_firstbit].u_int;
    if (firstbit == MICROPY_PY_MACHINE_SPI_LSB) {
        mp_raise_NotImplementedError(MP_ERROR_TEXT("LSB"));
    }

    int cs_pin = parse_optional_pin(args[ARG_cs].u_obj);

    mp_machine_hw_spi_device_obj_t *self = m_new_obj(mp_machine_hw_spi_device_obj_t);
    memset(self, 0, sizeof(mp_machine_hw_spi_device_obj_t));
    self->base.type = &mp_machine_hw_spi_device_type;
    self->spi_bus = MP_OBJ_TO_PTR(args[ARG_spi_bus].u_obj);
    self->freq = (uint32_t)args[ARG_freq].u_int;
    self->polarity = (uint8_t)args[ARG_polarity].u_int;
    self->phase = (uint8_t)args[ARG_phase].u_int;
    self->bits = (uint8_t)args[ARG_bits].u_int;
    self->firstbit = firstbit;
    self->cs = mp_obj_new_int(cs_pin);
    self->deinit = &machine_hw_spi_device_deinit_callback;

    rp2_spi_bus_prune_stale_devices(self->spi_bus);
    if (self->spi_bus->state == MP_SPI_STATE_STOPPED) {
        mp_machine_hw_spi_bus_initilize(self->spi_bus);
    }

    if (cs_pin >= 0) {
        mp_hal_pin_output((mp_hal_pin_obj_t)cs_pin);
        mp_hal_pin_write((mp_hal_pin_obj_t)cs_pin, 1);
    }

    self->active = true;
    mp_machine_hw_spi_bus_add_device(self);

    return MP_OBJ_FROM_PTR(self);
}

static void machine_hw_spi_device_init(mp_obj_base_t *self_in, size_t n_args, const mp_obj_t *pos_args, mp_map_t *kw_args) {
    SPI_UNUSED(self_in);
    SPI_UNUSED(n_args);
    SPI_UNUSED(pos_args);
    SPI_UNUSED(kw_args);
}

static void machine_hw_spi_device_transfer(mp_obj_base_t *self_in, size_t len, const uint8_t *src, uint8_t *dest) {
    mp_machine_hw_spi_device_obj_t *self = (mp_machine_hw_spi_device_obj_t *)self_in;

    if (len == 0) {
        return;
    }

    if (self->spi_bus->state == MP_SPI_STATE_STOPPED) {
        mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("transfer on deinitialized SPI"));
        return;
    }

    if (!self->active) {
        mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("SPI Device is no longer active"));
        return;
    }

    while (self->spi_bus->state == MP_SPI_STATE_SENDING) {}

    self->spi_bus->state = MP_SPI_STATE_SENDING;

    spi_inst_t *spi_inst = (spi_inst_t *)self->spi_bus->user_data;

    spi_set_baudrate(spi_inst, self->freq);
    spi_set_format(spi_inst, self->bits, self->polarity, self->phase, SPI_MSB_FIRST);

    int cs_pin = parse_optional_pin(self->cs);
    if (cs_pin >= 0) {
        mp_hal_pin_write((mp_hal_pin_obj_t)cs_pin, 0);
    }

    // Use DMA for large transfers if channels are available
    const size_t dma_min_size_threshold = 32;
    int chan_tx = -1;
    int chan_rx = -1;
    if (len >= dma_min_size_threshold && self->bits == 8) {
        chan_tx = dma_claim_unused_channel(false);
        chan_rx = dma_claim_unused_channel(false);
    }
    bool use_dma = chan_rx >= 0 && chan_tx >= 0;

    if (use_dma) {
        static const uint8_t dummy_tx = 0xFF;
        uint8_t dev_null = 0;

        dma_channel_config c = dma_channel_get_default_config(chan_tx);
        channel_config_set_transfer_data_size(&c, DMA_SIZE_8);
        channel_config_set_dreq(&c, spi_get_index(spi_inst) ? DREQ_SPI1_TX : DREQ_SPI0_TX);
        channel_config_set_read_increment(&c, src != NULL);
        channel_config_set_write_increment(&c, false);
        dma_channel_configure(chan_tx, &c,
            &spi_get_hw(spi_inst)->dr,
            src != NULL ? src : &dummy_tx,
            len,
            false);

        c = dma_channel_get_default_config(chan_rx);
        channel_config_set_transfer_data_size(&c, DMA_SIZE_8);
        channel_config_set_dreq(&c, spi_get_index(spi_inst) ? DREQ_SPI1_RX : DREQ_SPI0_RX);
        channel_config_set_read_increment(&c, false);
        channel_config_set_write_increment(&c, dest != NULL);
        dma_channel_configure(chan_rx, &c,
            dest != NULL ? dest : &dev_null,
            &spi_get_hw(spi_inst)->dr,
            len,
            false);

        dma_start_channel_mask((1u << chan_rx) | (1u << chan_tx));
        dma_channel_wait_for_finish_blocking(chan_rx);
        dma_channel_wait_for_finish_blocking(chan_tx);
    }

    if (chan_rx >= 0) {
        dma_channel_unclaim(chan_rx);
    }
    if (chan_tx >= 0) {
        dma_channel_unclaim(chan_tx);
    }

    if (!use_dma) {
        if (src != NULL && dest == NULL) {
            spi_write_blocking(spi_inst, src, len);
        } else if (src == NULL && dest != NULL) {
            spi_read_blocking(spi_inst, 0xFF, dest, len);
        } else if (src != NULL && dest != NULL) {
            spi_write_read_blocking(spi_inst, src, dest, len);
        }
    }

    if (cs_pin >= 0) {
        mp_hal_pin_write((mp_hal_pin_obj_t)cs_pin, 1);
    }

    self->spi_bus->state = MP_SPI_STATE_STARTED;
}

// Buffer protocol implementation for SPI Device.
// The buffer represents the SPI data FIFO.
static mp_int_t machine_hw_spi_device_get_buffer(mp_obj_t o_in, mp_buffer_info_t *bufinfo, mp_uint_t flags) {
    SPI_UNUSED(flags);
    mp_machine_hw_spi_device_obj_t *self = MP_OBJ_TO_PTR(o_in);
    spi_inst_t *spi_inst = (spi_inst_t *)self->spi_bus->user_data;

    bufinfo->len = 4;
    bufinfo->typecode = 'I';
    bufinfo->buf = (void *)&spi_get_hw(spi_inst)->dr;

    return 0;
}

static const mp_machine_spi_p_t machine_hw_spi_device_p = {
    .init = machine_hw_spi_device_init,
    .transfer = machine_hw_spi_device_transfer,
    .deinit = machine_hw_spi_device_deinit,
};

MP_DEFINE_CONST_OBJ_TYPE(
    mp_machine_hw_spi_device_type,
    MP_QSTR_Device,
    MP_TYPE_FLAG_NONE,
    make_new, machine_hw_spi_device_make_new,
    protocol, &machine_hw_spi_device_p,
    buffer, machine_hw_spi_device_get_buffer,
    locals_dict, &mp_machine_spi_locals_dict
);

static const mp_rom_map_elem_t machine_spi_bus_locals_dict_table[] = {
    { MP_ROM_QSTR(MP_QSTR___del__), MP_ROM_PTR(&machine_hw_spi_bus_deinit_obj) },
};
static MP_DEFINE_CONST_DICT(machine_spi_bus_locals_dict, machine_spi_bus_locals_dict_table);

MP_DEFINE_CONST_OBJ_TYPE(
    mp_machine_hw_spi_bus_type,
    MP_QSTR_Bus,
    MP_TYPE_FLAG_NONE,
    make_new, machine_hw_spi_bus_make_new,
    locals_dict, &machine_spi_bus_locals_dict
);

static const mp_rom_map_elem_t machine_spi_locals_dict_table[] = {
    { MP_ROM_QSTR(MP_QSTR___name__), MP_OBJ_NEW_QSTR(MP_QSTR_SPI) },
    { MP_ROM_QSTR(MP_QSTR_Bus),      (mp_obj_t)&mp_machine_hw_spi_bus_type },
    { MP_ROM_QSTR(MP_QSTR_Device),   (mp_obj_t)&mp_machine_hw_spi_device_type },
    { MP_ROM_QSTR(MP_QSTR_MSB),      MP_ROM_INT(MICROPY_PY_MACHINE_SPI_MSB) },
    { MP_ROM_QSTR(MP_QSTR_LSB),      MP_ROM_INT(MICROPY_PY_MACHINE_SPI_LSB) },
};
static MP_DEFINE_CONST_DICT(machine_spi_locals_dict, machine_spi_locals_dict_table);

MP_DEFINE_CONST_OBJ_TYPE(
    machine_spi_type,
    MP_QSTR_SPI,
    MP_TYPE_FLAG_NONE,
    locals_dict, &machine_spi_locals_dict
);

mp_obj_base_t *mp_hal_get_spi_obj(mp_obj_t o) {
    if (mp_obj_is_type(o, &mp_machine_hw_spi_device_type)) {
        return MP_OBJ_TO_PTR(o);
    }
    #if MICROPY_PY_MACHINE_SOFTSPI
    else if (mp_obj_is_type(o, &mp_machine_soft_spi_type)) {
        return MP_OBJ_TO_PTR(o);
    }
    #endif
    else {
        mp_raise_TypeError(MP_ERROR_TEXT("expecting an SPI object"));
    }
}
