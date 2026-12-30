/*
 * speed/vcpu-speed.c with a pretended Hypervisor.framework, for test_pi5_speed.py:
 * a virtual CPU that works all the time, and leaves the guest when it is told to.
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#define hv_vcpu_create fake_create
#define hv_vcpu_run fake_run
#define hv_vcpus_exit fake_exit
#include "vcpu-speed.c"

static _Atomic bool told;
static hv_vcpu_exit_t why = { .reason = HV_EXIT_REASON_CANCELED };

hv_return_t fake_create(hv_vcpu_t *handle, hv_vcpu_exit_t **exit, hv_vcpu_config_t config)
{
    (void)config;
    *handle = 1;
    *exit = &why;
    return HV_SUCCESS;
}

hv_return_t fake_run(hv_vcpu_t handle)
{
    (void)handle;
    while (!told)
        ;
    told = false;
    return HV_SUCCESS;
}

hv_return_t fake_exit(hv_vcpu_t *handles, uint32_t count)
{
    (void)handles;
    (void)count;
    told = true;
    return HV_SUCCESS;
}

int main(void)
{
    hv_vcpu_exit_t *exit;
    hv_vcpu_t handle;

    create(&handle, &exit, NULL);
    alarm(60); /* should nobody end it */
    for (;;)
        run(handle);
}
