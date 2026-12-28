/*
 * Instruments for the pins of a Raspberry Pi: a pulse source, a recorder and
 * a wire
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * They are what would be on the bench beside the board, so nothing here is
 * something the guest can see but by its pins. Each is added with -device:
 *
 *  pulse-source,pin=P     drives P with pulses, as a GPS receiver does, with
 *                         the errors its properties give it;
 *  pin-recorder,file=F    writes the changes of pins to a file, with their
 *                         time;
 *  pin-wire,from=P,to=Q   drives Q to the level of P.
 *
 * A pin is "GPIO0" to "GPIO53", or "SYNC_OUT", the pin of that name of the
 * Compute Module, which its BCM54210PE has. Times are of QEMU_CLOCK_VIRTUAL,
 * and are those an edge should have, not those QEMU got to it.
 */

#include "qemu/osdep.h"
#include <math.h>
#include "qemu/cutils.h"
#include "qemu/error-report.h"
#include "qemu/main-loop.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "qapi/qapi-builtin-type-infos.h"
#include "qapi/visitor.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/timed_irq.h"
#include "hw/gpio/rp1_gpio.h"
#include "hw/net/bcm54210pe.h"
#include "migration/vmstate.h"
#include "system/qtest.h"
#include "system/system.h"
#include "system/tcg.h"

#define SYNC_OUT_NAME   "SYNC_OUT"

typedef struct Pin {
    NotifierList *watchers;
    unsigned number;
    qemu_irq drive;             /* from outside: 0, 1, or -1 for nothing */
    bool level;                 /* as this was filled in */
} Pin;

static bool pin_find(const char *name, Pin *pin, Error **errp)
{
    Object *obj;
    unsigned n;

    if (!name) {
        error_setg(errp, "a pin is missing: GPIO0 to GPIO%d or " SYNC_OUT_NAME,
                   RP1_GPIO_NUM_PINS - 1);
        return false;
    }
    if (g_str_equal(name, SYNC_OUT_NAME)) {
        obj = object_resolve_path_type("", TYPE_BCM54210PE, NULL);
        if (!obj) {
            error_setg(errp, "this machine has no pin " SYNC_OUT_NAME
                       ": the raspi-cm5 has");
            return false;
        }
        *pin = (Pin) {
            .watchers = &BCM54210PE(obj)->watchers,
            .drive = qdev_get_gpio_in_named(DEVICE(obj), "sync", 0),
            .level = BCM54210PE(obj)->pin_level,
        };
        return true;
    }
    obj = object_resolve_path_type("", TYPE_RP1_GPIO, NULL);
    if (!obj) {
        error_setg(errp, "this machine has no RP1");
        return false;
    }
    if (!g_str_has_prefix(name, "GPIO") ||
        qemu_strtoui(name + 4, NULL, 10, &n) < 0 || n >= RP1_GPIO_NUM_PINS) {
        error_setg(errp, "there is no pin '%s': GPIO0 to GPIO%d or "
                   SYNC_OUT_NAME, name, RP1_GPIO_NUM_PINS - 1);
        return false;
    }
    *pin = (Pin) {
        .watchers = &RP1_GPIO(obj)->watchers,
        .number = n,
        .drive = qdev_get_gpio_in(DEVICE(obj), n),
        .level = extract64(RP1_GPIO(obj)->level, n, 1),
    };
    return true;
}

/* The guest's time is the host's then, and the instruments' is worth no more */
static void pin_tools_check_time(const char *what)
{
    if (!tcg_enabled() && !qtest_enabled()) {
        warn_report_once("%s: with hardware acceleration the guest runs in the "
                         "host's time: what it does and when has the host's "
                         "delays in it", what);
    }
}

/*
 * The pulse source
 */

#define TYPE_PULSE_SOURCE "pulse-source"
OBJECT_DECLARE_SIMPLE_TYPE(PulseSourceState, PULSE_SOURCE)

/*
 * The clock the pulses are of has an error of "error-ppt" parts in 10^12, to
 * which each pulse adds a step of a random walk: over a second, one of
 * standard deviation "wander-ppt". An edge is off its clock by "jitter" ns,
 * its standard deviation, each on its own. Out of a million pulses about
 * "missing-ppm" do not come. The numbers are those of "seed", the same on
 * every run. "period", "width" and "offset", the time of the first pulse,
 * are in nanoseconds; "error-ppt" and "enabled" may change while the machine
 * runs. "sent" counts the pulses that went out.
 */
struct PulseSourceState {
    DeviceState parent_obj;

    char *pin_name;
    uint64_t period;
    uint64_t width;
    uint64_t offset;
    int64_t error_ppt;
    uint32_t wander_ppt;
    uint32_t jitter;
    uint32_t missing_ppm;
    uint64_t seed;
    bool enabled;

    Pin pin;
    QEMUTimer *timer;
    uint64_t random;            /* the generator's state */
    uint64_t count;             /* of periods */
    double phase;               /* what the clock is ahead of its nominal, ns */
    double walk;                /* what wander has made of the error, ppt */
    int64_t rise;               /* of the pulse to come or going on */
    bool high;
    bool skip;
    uint64_t sent;
};

/* SplitMix64: any seed will do, and it is the same on every host */
static uint64_t pulse_source_random(PulseSourceState *s)
{
    uint64_t z = s->random += 0x9e3779b97f4a7c15ULL;

    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

/* Over 0, up to 1 */
static double pulse_source_uniform(PulseSourceState *s)
{
    return ((pulse_source_random(s) >> 11) + 1) * 0x1p-53;
}

/* Of standard deviation 1: the Box-Muller transform */
static double pulse_source_normal(PulseSourceState *s)
{
    double radius = sqrt(-2 * log(pulse_source_uniform(s)));

    return radius * cos(2 * M_PI * pulse_source_uniform(s));
}

/* Work out the next pulse; each takes the same numbers, used or not */
static void pulse_source_next(PulseSourceState *s)
{
    double wander = pulse_source_normal(s);
    double jitter = pulse_source_normal(s);
    double missing = pulse_source_uniform(s);

    s->rise = s->offset + s->count * s->period -
              llrint(s->phase + jitter * s->jitter);
    s->skip = missing * 1000000 <= s->missing_ppm;

    s->walk += wander * s->wander_ppt *
               sqrt((double)s->period / NANOSECONDS_PER_SECOND);
    s->phase += s->period * (s->error_ppt + s->walk) * 1e-12;
    s->count++;
}

static void pulse_source_tick(void *opaque)
{
    PulseSourceState *s = opaque;

    if (s->high) {
        s->high = false;
        timed_irq_set(s->pin.drive, 0, s->rise + s->width);
        pulse_source_next(s);
    } else if (s->skip || !s->enabled) {
        pulse_source_next(s);
    } else {
        s->high = true;
        s->sent++;
        timed_irq_set(s->pin.drive, 1, s->rise);
    }
    timer_mod(s->timer, s->high ? s->rise + s->width : s->rise);
}

static void pulse_source_realize(DeviceState *dev, Error **errp)
{
    PulseSourceState *s = PULSE_SOURCE(dev);

    if (!pin_find(s->pin_name, &s->pin, errp)) {
        return;
    }
    if (s->period > INT32_MAX * 1000LL || !s->width ||
        s->width >= s->period / 2) {
        error_setg(errp, "a period is up to %" PRId64 " ns, and a pulse is "
                   "shorter than half of it", INT32_MAX * 1000LL);
        return;
    }
    /* A tenth of a period away, an edge could be on the wrong side of another */
    if (s->jitter > s->period / 100) {
        error_setg(errp, "jitter is up to a hundredth of the period");
        return;
    }
    if (s->offset > INT64_MAX / 2) {
        error_setg(errp, "the offset is too large");
        return;
    }
    pin_tools_check_time(TYPE_PULSE_SOURCE);
    s->random = s->seed;
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, pulse_source_tick, s);
    qemu_set_irq(s->pin.drive, 0);
    pulse_source_next(s);
    timer_mod(s->timer, s->rise);
}

static void pulse_source_unrealize(DeviceState *dev)
{
    PulseSourceState *s = PULSE_SOURCE(dev);

    qemu_set_irq(s->pin.drive, -1);
    timer_free(s->timer);
}

static void pulse_source_get_error(Object *obj, Visitor *v, const char *name,
                                   void *opaque, Error **errp)
{
    visit_type_int64(v, name, &PULSE_SOURCE(obj)->error_ppt, errp);
}

static void pulse_source_set_error(Object *obj, Visitor *v, const char *name,
                                   void *opaque, Error **errp)
{
    int64_t value;

    if (!visit_type_int64(v, name, &value, errp)) {
        return;
    }
    if (value < -10000000000LL || value > 10000000000LL) {
        error_setg(errp, "%s is up to 10^10, one per cent", name);
        return;
    }
    PULSE_SOURCE(obj)->error_ppt = value;
}

static bool pulse_source_get_enabled(Object *obj, Error **errp)
{
    return PULSE_SOURCE(obj)->enabled;
}

static void pulse_source_set_enabled(Object *obj, bool value, Error **errp)
{
    PULSE_SOURCE(obj)->enabled = value;
}

static void pulse_source_init(Object *obj)
{
    PulseSourceState *s = PULSE_SOURCE(obj);

    s->enabled = true;
    object_property_add_uint64_ptr(obj, "sent", &s->sent, OBJ_PROP_FLAG_READ);
}

static const Property pulse_source_properties[] = {
    DEFINE_PROP_STRING("pin", PulseSourceState, pin_name),
    DEFINE_PROP_UINT64("period", PulseSourceState, period,
                       NANOSECONDS_PER_SECOND),
    DEFINE_PROP_UINT64("width", PulseSourceState, width, 100000),
    DEFINE_PROP_UINT64("offset", PulseSourceState, offset,
                       NANOSECONDS_PER_SECOND),
    DEFINE_PROP_UINT32("wander-ppt", PulseSourceState, wander_ppt, 0),
    DEFINE_PROP_UINT32("jitter", PulseSourceState, jitter, 0),
    DEFINE_PROP_UINT32("missing-ppm", PulseSourceState, missing_ppm, 0),
    DEFINE_PROP_UINT64("seed", PulseSourceState, seed, 1),
};

static const VMStateDescription vmstate_pulse_source = {
    .name = TYPE_PULSE_SOURCE,
    .unmigratable = 1,
};

static void pulse_source_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "Pulses on a pin of a Raspberry Pi, with a clock's errors";
    dc->realize = pulse_source_realize;
    dc->unrealize = pulse_source_unrealize;
    dc->vmsd = &vmstate_pulse_source;
    device_class_set_props(dc, pulse_source_properties);
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
    object_class_property_add(klass, "error-ppt", "int", &int64_type_info,
                              pulse_source_get_error, pulse_source_set_error,
                              NULL, NULL);
    object_class_property_add_bool(klass, "enabled", pulse_source_get_enabled,
                                   pulse_source_set_enabled);
}

/*
 * The recorder
 */

#define TYPE_PIN_RECORDER "pin-recorder"
OBJECT_DECLARE_SIMPLE_TYPE(PinRecorderState, PIN_RECORDER)

#define PIN_RECORDER_FLUSH_MS   100

typedef struct RecordedPin {
    Notifier notifier;
    PinRecorderState *recorder;
    char *name;
    Pin pin;
} RecordedPin;

/*
 * A line for each change: the time in nanoseconds, the pin and its level, in
 * the order QEMU got to them, which may differ from that of the times by
 * microseconds. First, a line for each pin with its level at the start.
 * "pins" are separated by colons; all that have a name on the 40-pin header
 * and SYNC_OUT without it.
 */
struct PinRecorderState {
    DeviceState parent_obj;

    char *pins;
    char *file_name;

    FILE *file;
    RecordedPin *pin;
    unsigned num_pins;
    QEMUTimer *flush;
    Notifier exit;
};

static void pin_recorder_write(RecordedPin *p, int64_t when, bool level)
{
    PinRecorderState *s = p->recorder;

    if (fprintf(s->file, "%" PRId64 " %s %d\n", when, p->name, level) < 0) {
        error_report_once("pin-recorder: cannot write to %s: %s",
                          s->file_name, strerror(errno));
    }
    /* What a killed QEMU leaves lacks at most this */
    if (!timer_pending(s->flush)) {
        timer_mod(s->flush, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) +
                            PIN_RECORDER_FLUSH_MS);
    }
}

static void pin_recorder_notify(Notifier *notifier, void *data)
{
    RecordedPin *p = container_of(notifier, RecordedPin, notifier);
    TimedEdge *edge = data;

    if (edge->pin == p->pin.number) {
        pin_recorder_write(p, edge->when, edge->level);
    }
}

static void pin_recorder_flush(void *opaque)
{
    fflush(PIN_RECORDER(opaque)->file);
}

static void pin_recorder_exit(Notifier *notifier, void *data)
{
    fflush(container_of(notifier, PinRecorderState, exit)->file);
}

static char *pin_recorder_all_pins(void)
{
    GString *all = g_string_new("GPIO0");

    for (int i = 1; i < 28; i++) {
        g_string_append_printf(all, ":GPIO%d", i);
    }
    if (object_resolve_path_type("", TYPE_BCM54210PE, NULL)) {
        g_string_append(all, ":" SYNC_OUT_NAME);
    }
    return g_string_free(all, false);
}

static void pin_recorder_realize(DeviceState *dev, Error **errp)
{
    PinRecorderState *s = PIN_RECORDER(dev);
    g_autofree char *list = s->pins ? g_strdup(s->pins)
                                    : pin_recorder_all_pins();
    g_auto(GStrv) names = g_strsplit(list, ":", 0);
    unsigned num = g_strv_length(names);
    g_autofree RecordedPin *pins = g_new0(RecordedPin, num);

    if (!s->file_name) {
        error_setg(errp, "a pin-recorder needs a file");
        return;
    }
    for (unsigned i = 0; i < num; i++) {
        if (!pin_find(names[i], &pins[i].pin, errp)) {
            return;
        }
    }
    s->file = fopen(s->file_name, "w");
    if (!s->file) {
        error_setg_file_open(errp, errno, s->file_name);
        return;
    }
    pin_tools_check_time(TYPE_PIN_RECORDER);
    s->flush = timer_new_ms(QEMU_CLOCK_REALTIME, pin_recorder_flush, s);
    s->pin = g_steal_pointer(&pins);
    s->num_pins = num;
    for (unsigned i = 0; i < num; i++) {
        RecordedPin *p = &s->pin[i];

        p->recorder = s;
        p->name = g_strdup(names[i]);
        p->notifier.notify = pin_recorder_notify;
        pin_recorder_write(p, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL),
                           p->pin.level);
        notifier_list_add(p->pin.watchers, &p->notifier);
    }
    s->exit.notify = pin_recorder_exit;
    qemu_add_exit_notifier(&s->exit);
}

static void pin_recorder_unrealize(DeviceState *dev)
{
    PinRecorderState *s = PIN_RECORDER(dev);

    qemu_remove_exit_notifier(&s->exit);
    for (unsigned i = 0; i < s->num_pins; i++) {
        notifier_remove(&s->pin[i].notifier);
        g_free(s->pin[i].name);
    }
    g_free(s->pin);
    timer_free(s->flush);
    fclose(s->file);
}

static const Property pin_recorder_properties[] = {
    DEFINE_PROP_STRING("pins", PinRecorderState, pins),
    DEFINE_PROP_STRING("file", PinRecorderState, file_name),
};

static const VMStateDescription vmstate_pin_recorder = {
    .name = TYPE_PIN_RECORDER,
    .unmigratable = 1,
};

static void pin_recorder_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "Recorder of the pins of a Raspberry Pi";
    dc->realize = pin_recorder_realize;
    dc->unrealize = pin_recorder_unrealize;
    dc->vmsd = &vmstate_pin_recorder;
    device_class_set_props(dc, pin_recorder_properties);
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
}

/*
 * The wire
 */

#define TYPE_PIN_WIRE "pin-wire"
OBJECT_DECLARE_SIMPLE_TYPE(PinWireState, PIN_WIRE)

/* One way only: "from" is the end that something drives */
struct PinWireState {
    DeviceState parent_obj;

    char *from_name;
    char *to_name;

    Pin from;
    Pin to;
    Notifier notifier;
};

static void pin_wire_notify(Notifier *notifier, void *data)
{
    PinWireState *s = container_of(notifier, PinWireState, notifier);
    TimedEdge *edge = data;

    if (edge->pin == s->from.number) {
        timed_irq_set(s->to.drive, edge->level, edge->when);
    }
}

static void pin_wire_realize(DeviceState *dev, Error **errp)
{
    PinWireState *s = PIN_WIRE(dev);

    if (!pin_find(s->from_name, &s->from, errp) ||
        !pin_find(s->to_name, &s->to, errp)) {
        return;
    }
    if (g_str_equal(s->from_name, s->to_name)) {
        error_setg(errp, "a pin-wire joins two pins");
        return;
    }
    qemu_set_irq(s->to.drive, s->from.level);
    s->notifier.notify = pin_wire_notify;
    notifier_list_add(s->from.watchers, &s->notifier);
}

static void pin_wire_unrealize(DeviceState *dev)
{
    PinWireState *s = PIN_WIRE(dev);

    notifier_remove(&s->notifier);
    qemu_set_irq(s->to.drive, -1);
}

static const Property pin_wire_properties[] = {
    DEFINE_PROP_STRING("from", PinWireState, from_name),
    DEFINE_PROP_STRING("to", PinWireState, to_name),
};

static const VMStateDescription vmstate_pin_wire = {
    .name = TYPE_PIN_WIRE,
    .unmigratable = 1,
};

static void pin_wire_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "Wire between two pins of a Raspberry Pi";
    dc->realize = pin_wire_realize;
    dc->unrealize = pin_wire_unrealize;
    dc->vmsd = &vmstate_pin_wire;
    device_class_set_props(dc, pin_wire_properties);
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
}

static const TypeInfo pin_tools_types[] = {
    {
        .name           = TYPE_PULSE_SOURCE,
        .parent         = TYPE_DEVICE,
        .instance_size  = sizeof(PulseSourceState),
        .instance_init  = pulse_source_init,
        .class_init     = pulse_source_class_init,
    },
    {
        .name           = TYPE_PIN_RECORDER,
        .parent         = TYPE_DEVICE,
        .instance_size  = sizeof(PinRecorderState),
        .class_init     = pin_recorder_class_init,
    },
    {
        .name           = TYPE_PIN_WIRE,
        .parent         = TYPE_DEVICE,
        .instance_size  = sizeof(PinWireState),
        .class_init     = pin_wire_class_init,
    },
};

DEFINE_TYPES(pin_tools_types)
