// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Divide the clock on one pin by an even number on another, with one state
 * machine of the RP1's PIO: a word clock from a bit clock, for example.
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * cc -o pio-divider pio-divider.c $(pkg-config --cflags --libs libpio)
 * ./pio-divider INPUT-PIN OUTPUT-PIN DIVIDER SECONDS
 */

#include <piolib/piolib.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    unsigned in, out, divider, seconds;
    uint16_t code[10];
    pio_program_t program = {
        .instructions = code, .length = 10, .origin = -1
    };
    pio_sm_config config;
    int sm, offset;
    PIO pio;

    if (argc != 5) {
        fprintf(stderr, "usage: %s INPUT-PIN OUTPUT-PIN DIVIDER SECONDS\n",
                argv[0]);
        return 2;
    }
    in = atoi(argv[1]);
    out = atoi(argv[2]);
    divider = atoi(argv[3]);
    seconds = atoi(argv[4]);
    if (divider < 2 || divider % 2) {
        fprintf(stderr, "the divider must be even\n");
        return 2;
    }

    /* What encodes instructions asks the PIO that is open what it knows */
    pio = pio0;

    /* Twice: count half of the rising edges, then change the output */
    for (int half = 0; half < 2; half++) {
        uint16_t *p = &code[5 * half];

        p[0] = pio_encode_mov(pio_x, pio_osr);
        p[1] = pio_encode_wait_pin(false, 0);
        p[2] = pio_encode_wait_pin(true, 0);
        p[3] = pio_encode_jmp_x_dec(5 * half + 1);
        p[4] = pio_encode_set(pio_pins, !half);
    }

    sm = pio_claim_unused_sm(pio, true);
    offset = pio_add_program(pio, &program);
    pio_gpio_init(pio, in);
    pio_gpio_init(pio, out);
    pio_sm_set_consecutive_pindirs(pio, sm, in, 1, false);
    pio_sm_set_consecutive_pindirs(pio, sm, out, 1, true);

    config = pio_get_default_sm_config();
    sm_config_set_wrap(&config, offset, offset + program.length - 1);
    sm_config_set_in_pins(&config, in);
    sm_config_set_set_pins(&config, out, 1);
    pio_sm_init(pio, sm, offset, &config);
    pio_sm_put_blocking(pio, sm, divider / 2 - 1);
    pio_sm_exec(pio, sm, pio_encode_pull(false, true));
    pio_sm_exec(pio, sm, pio_encode_set(pio_pins, 0));
    pio_sm_set_enabled(pio, sm, true);
    printf("divides GPIO%u by %u on GPIO%u\n", in, divider, out);
    fflush(stdout);

    sleep(seconds);
    pio_sm_set_enabled(pio, sm, false);
    pio_remove_program(pio, &program, offset);
    pio_sm_unclaim(pio, sm);
    return 0;
}
