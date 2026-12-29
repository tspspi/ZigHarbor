#include "radio.h"
#include "json.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct harness {
    unsigned sent, responses, timeouts, indications;
    struct mt_frame last;
};

static void seen(void *context, const struct mt_frame *frame)
{
    struct harness *harness = context;
    ++harness->indications;
    harness->last = *frame;
}

static void replied(void *context, const struct mt_frame *frame)
{
    struct harness *harness = context;
    if (frame) {
        ++harness->responses;
        harness->last = *frame;
    } else {
        ++harness->timeouts;
    }
}

static bool sent(void *context, const uint8_t *bytes, size_t count)
{
    struct harness *harness = context;
    assert(count >= 5 && bytes[0] == 0xfe);
    ++harness->sent;
    return true;
}

static void framing(void)
{
    struct mt_parser parser = {0};
    struct harness recorder = {0};
    struct mt_frame frame = {.cmd0 = 0x44, .cmd1 = 0x81, .length = 3,
        .data = {0, 0xfe, 0x5a}};
    uint8_t encoded[MT_MAX_FRAME];
    size_t size = mt_encode(&frame, encoded);
    const uint8_t lead[] = {0xaa, 0xfe, 0xff};
    mt_feed(&parser, lead, sizeof(lead), seen, &recorder);
    assert(parser.invalid == 1 && recorder.indications == 0);
    uint8_t bad[] = {0xfe, 1, 0x40, 0x01, 0x22, 0x01};
    mt_feed(&parser, bad, sizeof(bad), seen, &recorder);
    assert(parser.invalid == 2 && recorder.indications == 0);
    for (size_t i = 0; i < size; ++i)
        mt_feed(&parser, encoded + i, 1, seen, &recorder);
    assert(recorder.indications == 1 && recorder.last.length == 3 &&
        !memcmp(recorder.last.data, frame.data, frame.length));
    frame.length = MT_MAX_PAYLOAD;
    memset(frame.data, 0xfe, frame.length);
    size = mt_encode(&frame, encoded);
    mt_feed(&parser, encoded, size, seen, &recorder);
    assert(recorder.indications == 2 && recorder.last.length == MT_MAX_PAYLOAD);
}

static void transactions(void)
{
    struct harness recorder = {0};
    struct mt_link link = {.context = &recorder, .send = sent,
        .indication = seen, .indication_context = &recorder};
    struct mt_frame command = {.cmd0 = MT_SREQ | ZNP_SYS, .cmd1 = ZNP_VERSION};
    mt_link_connect(&link);
    assert(mt_link_request(&link, &command, 50, replied, &recorder));
    assert(!mt_link_request(&link, &command, 50, replied, &recorder));
    uint8_t bytes[MT_MAX_FRAME];
    struct mt_frame async = {.cmd0 = MT_AREQ | ZNP_ZDO, .cmd1 = ZNP_ANNOUNCE};
    mt_link_feed(&link, bytes, mt_encode(&async, bytes));
    assert(recorder.indications == 1 && recorder.responses == 0);
    struct mt_frame response = {.cmd0 = MT_SRSP | ZNP_SYS, .cmd1 = ZNP_GET_EXTADDR};
    mt_link_feed(&link, bytes, mt_encode(&response, bytes));
    assert(recorder.responses == 0);
    mt_link_tick(&link, 50);
    assert(!link.online && recorder.timeouts == 1);
    response.cmd1 = ZNP_VERSION;
    mt_link_feed(&link, bytes, mt_encode(&response, bytes));
    assert(recorder.responses == 0);
    assert(!mt_link_request(&link, &command, 100, replied, &recorder));
    mt_link_connect(&link);
    assert(mt_link_request(&link, &command, 100, replied, &recorder));
    mt_link_feed(&link, bytes, mt_encode(&response, bytes));
    assert(recorder.responses == 1 && recorder.sent == 2);
    mt_link_disconnect(&link);
    assert(recorder.timeouts == 1);
}

static void json_validation(void)
{
    const char *invalid[] = {
        "{\"x\":1,\"x\":2}", "{\"x\":{\"y\":1,\"\\u0079\":2}}",
        "{\"n\":01}", "1.", "1e", "null false", "\"\\u0000\"", "\"\xc0\x80\"",
        "{\"string\":\"\001\"}", "\"\\ud800\"", "[1,]", "[] \v"
    };
    for (size_t i = 0; i < sizeof(invalid) / sizeof(*invalid); ++i)
        assert(!zh_json_parse(invalid[i], strlen(invalid[i])));
    char deep[81];
    memset(deep, '[', 40);
    deep[40] = '0';
    memset(deep + 41, ']', 40);
    assert(!zh_json_parse(deep, sizeof(deep)));
    static const char valid[] = "{\"x\":1,\"X\":2,\"str\":\"\xe2\x82\xac\",\"n\":-1.25e+2} \n";
    cJSON *root = zh_json_parse(valid, sizeof(valid) - 1);
    assert(root && zh_field(root, "x")->valueint == 1 && zh_field(root, "X")->valueint == 2);
    cJSON_Delete(root);
}

static void clean_state(const char *state_path)
{
    char path[512];
    const char *files[] = {"nodes/00124b0000000001.json", "nodes/00124b0000000002.json",
        "network.json", ".lock"};
    for (size_t i = 0; i < sizeof(files) / sizeof(*files); ++i) {
        snprintf(path, sizeof(path), "%s/%s", state_path, files[i]);
        assert(!unlink(path) || errno == ENOENT);
    }
    snprintf(path, sizeof(path), "%s/nodes", state_path);
    assert(!rmdir(path));
}

static void tick_radio(struct zh_radio *radio, uint64_t *now, unsigned ticks)
{
    for (unsigned i = 0; i < ticks; ++i) {
        *now += 10;
        zh_radio_tick(radio, *now, INT64_C(1700000000000) + (int64_t)*now);
    }
}

static void simulation(void)
{
    char directory[] = "/tmp/zigharbor-core.XXXXXX";
    assert(mkdtemp(directory));
    struct zh_registry *registry = calloc(1, sizeof(*registry));
    struct zh_radio *radio = calloc(1, sizeof(*radio));
    assert(registry && radio);
    struct zh_serial_config cfg = {.simulated = 1, .simulation_period_ms = 250};
    uint64_t now = 0;
    assert(!zh_registry_open(registry, directory));
    zh_radio_init(radio, &cfg, registry, NULL, NULL);
    tick_radio(radio, &now, 20);
    assert(radio->stage == ZH_RADIO_READY && radio->join_state == ZH_JOIN_CLOSED);
    assert(registry->count == 0 && zh_radio_join(radio, 60));
    tick_radio(radio, &now, 100);
    assert(radio->join_state == ZH_JOIN_OPEN && registry->count == 2);
    struct zh_node *contact = zh_node_find(registry, "00124b0000000001");
    struct zh_node *motion = zh_node_find(registry, "00124b0000000002");
    assert(contact && contact->profile == ZH_CONTACT && contact->interview == ZH_READY);
    assert(motion && motion->profile == ZH_MOTION && motion->interview == ZH_READY);
    assert(contact->has_state && motion->has_state);
    uint64_t join_until = radio->join_until;
    int64_t closes_at_ms = radio->join_closes_at_ms;
    assert(closes_at_ms == INT64_C(1700000000000) + (int64_t)join_until);
    now += 10;
    zh_radio_tick(radio, now, INT64_C(1700003600000) + (int64_t)now);
    assert(radio->join_state == ZH_JOIN_OPEN && radio->join_until == join_until &&
        radio->join_closes_at_ms == closes_at_ms);
    contact->trace_enabled = true;
    tick_radio(radio, &now, 6500);
    assert(radio->join_state == ZH_JOIN_CLOSED && !radio->join_until && !radio->join_closes_at_ms);
    assert(contact->trace_used == ZH_TRACE_COUNT && contact->trace_dropped > 0);
    int64_t last = contact->observed_ms;
    strcpy(contact->location, "North entry");
    zh_registry_flush(registry);
    assert(!registry->storage_error);
    zh_radio_close(radio);
    zh_registry_close(registry);
    memset(registry, 0, sizeof(*registry));
    assert(!zh_registry_open(registry, directory));
    contact = zh_node_find(registry, "00124b0000000001");
    assert(contact && !contact->joined && contact->observed_ms == last &&
        !strcmp(contact->location, "North entry"));
    zh_radio_init(radio, &cfg, registry, NULL, NULL);
    tick_radio(radio, &now, 100);
    assert(radio->stage == ZH_RADIO_READY && radio->join_state == ZH_JOIN_CLOSED &&
        contact->joined && contact->has_state);
    zh_radio_close(radio);
    tick_radio(radio, &now, 100);
    assert(radio->stage == ZH_RADIO_READY && radio->join_state == ZH_JOIN_CLOSED);
    zh_radio_close(radio);
    zh_registry_close(registry);
    free(registry);
    free(radio);
    clean_state(directory);
    assert(!rmdir(directory));
}

static int serial_peer(const char *link)
{
    int fd = posix_openpt(O_RDWR | O_NOCTTY);
    assert(fd >= 0 && !fcntl(fd, F_SETFL, O_NONBLOCK));
    assert(!grantpt(fd) && !unlockpt(fd));
    char *device = ptsname(fd);
    assert(device && !symlink(device, link));
    return fd;
}

static void peer_tick(struct zh_radio *radio, struct znp_sim *peer, int fd,
    uint64_t *now, unsigned ticks)
{
    for (unsigned i = 0; i < ticks; ++i) {
        tick_radio(radio, now, 1);
        znp_sim_tick(peer, *now);
        uint8_t bytes[MT_MAX_FRAME];
        ssize_t size = read(fd, bytes, sizeof(bytes));
        if (size > 0)
            assert(znp_sim_send(peer, bytes, (size_t)size));
        else if (size < 0)
            assert(errno == EAGAIN || errno == EIO || errno == EINTR);
        size_t available = znp_sim_read(peer, bytes, sizeof(bytes));
        if (available)
            assert(write(fd, bytes, available) == (ssize_t)available);
    }
}

static void serial_reconnect(void)
{
    char directory[] = "/tmp/zigharbor-pty.XXXXXX";
    assert(mkdtemp(directory));
    struct zh_registry *registry = calloc(1, sizeof(*registry));
    struct zh_radio *radio = calloc(1, sizeof(*radio));
    struct znp_sim *peer = calloc(1, sizeof(*peer));
    assert(registry && radio && peer);
    assert(!zh_registry_open(registry, directory));
    const char network[] = "{\"version\":1,\"coordinator\":\"00124b0000000000\","
        "\"extended_pan\":\"00124b0000000000\",\"simulated\":false}";
    cJSON *state = zh_json_parse(network, sizeof(network) - 1);
    assert(state && !zh_json_write_at(registry->root, "network.json", state));
    cJSON_Delete(state);
    struct zh_serial_config cfg = {.baud = 115200, .data_bits = 8, .stop_bits = 1, .parity = "none"};
    snprintf(cfg.path, sizeof(cfg.path), "%s/adapter", directory);
    int fd = serial_peer(cfg.path);
    uint64_t now = 0;
    znp_sim_connect(peer, 500, 0);
    zh_radio_init(radio, &cfg, registry, NULL, NULL);
    peer_tick(radio, peer, fd, &now, 100);
    assert(radio->stage == ZH_RADIO_READY && radio->join_state == ZH_JOIN_CLOSED);
    assert(!close(fd) && !unlink(cfg.path));
    tick_radio(radio, &now, 50);
    assert(radio->stage == ZH_RADIO_DOWN && radio->join_state == ZH_JOIN_UNKNOWN);
    fd = serial_peer(cfg.path);
    znp_sim_connect(peer, 500, 0);
    peer_tick(radio, peer, fd, &now, 200);
    assert(radio->stage == ZH_RADIO_READY && radio->join_state == ZH_JOIN_CLOSED);
    zh_radio_close(radio);
    assert(!close(fd) && !unlink(cfg.path));
#ifdef __FreeBSD__
    char alias[ZH_PATH];
    strcpy(cfg.serial_alias_dir, directory);
    strcpy(cfg.usb_serial, "fixture-serial");
    snprintf(alias, sizeof(alias), "%s/fixture-serial", directory);
    cfg.path[0] = 0;
    fd = serial_peer(alias);
    znp_sim_connect(peer, 500, 0);
    zh_radio_init(radio, &cfg, registry, NULL, NULL);
    peer_tick(radio, peer, fd, &now, 100);
    assert(radio->stage == ZH_RADIO_READY && radio->join_state == ZH_JOIN_CLOSED);
    assert(!close(fd) && !unlink(alias));
    tick_radio(radio, &now, 50);
    assert(radio->stage == ZH_RADIO_DOWN);
    fd = serial_peer(alias);
    znp_sim_connect(peer, 500, 0);
    peer_tick(radio, peer, fd, &now, 200);
    assert(radio->stage == ZH_RADIO_READY && radio->join_state == ZH_JOIN_CLOSED);
    zh_radio_close(radio);
    assert(!close(fd) && !unlink(alias));
#endif
    zh_registry_close(registry);
    free(peer);
    free(radio);
    free(registry);
    clean_state(directory);
    assert(!rmdir(directory));
}

static void physical_startup_fixture(void)
{
    char directory[] = "/tmp/zigharbor-formation.XXXXXX";
    assert(mkdtemp(directory));
    struct zh_registry *registry = calloc(1, sizeof(*registry));
    struct zh_radio *radio = calloc(1, sizeof(*radio));
    struct znp_sim *peer = calloc(1, sizeof(*peer));
    assert(registry && radio && peer && !zh_registry_open(registry, directory));

    struct zh_serial_config cfg = {
        .baud = 115200, .data_bits = 8, .stop_bits = 1, .parity = "none"
    };
    snprintf(cfg.path, sizeof(cfg.path), "%s/adapter", directory);
    int fd = serial_peer(cfg.path);
    uint64_t now = 0;
    znp_sim_connect(peer, 500, 0);
    znp_sim_blank(peer);
    peer->idle_ieee_placeholder = true;
    peer->incoming_trailer = true;
    zh_radio_init(radio, &cfg, registry, NULL, NULL);
    peer_tick(radio, peer, fd, &now, 150);
    assert(radio->stage == ZH_RADIO_MISMATCH && !peer->nv_writes);

    struct zh_network_config form = {.mode = ZH_NETWORK_FORM, .pan_id = 0x462e,
        .channel = 20, .coordinator = "00124b0000000000",
        .extended_pan = "1234567890abcdef"};
    struct zh_network_config wrong_coordinator = form;
    strcpy(wrong_coordinator.coordinator, "00124b0000000099");
    assert(!zh_radio_network_action(radio, &wrong_coordinator));
    peer->configured_pan_id = 0x4321;
    assert(zh_radio_network_action(radio, &form));
    peer_tick(radio, peer, fd, &now, 750);
    assert(radio->stage == ZH_RADIO_MISMATCH && !peer->nv_writes && !peer->formation_requests);
    peer->configured_pan_id = 0;
    assert(zh_radio_network_action(radio, &form));
    peer_tick(radio, peer, fd, &now, 750);
    struct zh_network_identity identity;
    assert(zh_network_load(registry->root, "network.json", &identity) == 1);
    assert(!identity.simulated && identity.pan_id == form.pan_id && identity.channel == form.channel &&
        !strcmp(identity.extended_pan, form.extended_pan));
    assert(peer->nv_writes == 7 && peer->formation_requests == 1);
    assert(radio->stage == ZH_RADIO_READY && radio->join_state == ZH_JOIN_CLOSED);
    assert(!zh_radio_network_action(radio, &form));

    assert(zh_radio_join(radio, 60));
    peer_tick(radio, peer, fd, &now, 250);
    struct zh_node *contact = zh_node_find(registry, "00124b0000000001");
    struct zh_node *motion = zh_node_find(registry, "00124b0000000002");
    assert(contact && contact->has_state && contact->profile == ZH_CONTACT && !contact->simulated);
    assert(motion && motion->has_state && motion->profile == ZH_MOTION && !motion->simulated);

    /* Live reopen retains the endpoint. A radio power cycle does not. */
    struct zh_network_config known = {0};
    assert(zh_radio_network_action(radio, &known));
    peer_tick(radio, peer, fd, &now, 250);
    assert(radio->stage == ZH_RADIO_READY && radio->join_state == ZH_JOIN_CLOSED);
    assert(peer->formation_requests == 1 && peer->nv_writes == 7);
    zh_radio_close(radio);
    assert(!close(fd) && !unlink(cfg.path));
    znp_sim_power_cycle(peer);
    fd = serial_peer(cfg.path);
    peer_tick(radio, peer, fd, &now, 250);
    assert(radio->stage == ZH_RADIO_READY && radio->join_state == ZH_JOIN_CLOSED);
    assert(peer->formation_requests == 1 && peer->nv_writes == 7);
    zh_radio_close(radio);
    assert(!close(fd) && !unlink(cfg.path));
    zh_registry_close(registry);
    clean_state(directory);
    assert(!rmdir(directory));
    free(peer);
    free(radio);
    free(registry);
}

static void adoption_fixture(void)
{
    char directory[] = "/tmp/zigharbor-adoption.XXXXXX";
    assert(mkdtemp(directory));
    struct zh_registry *registry = calloc(1, sizeof(*registry));
    struct zh_radio *radio = calloc(1, sizeof(*radio));
    struct znp_sim *peer = calloc(1, sizeof(*peer));
    assert(registry && radio && peer && !zh_registry_open(registry, directory));
    struct zh_serial_config cfg = {
        .baud = 115200, .data_bits = 8, .stop_bits = 1, .parity = "none"
    };
    snprintf(cfg.path, sizeof(cfg.path), "%s/adapter", directory);
    int fd = serial_peer(cfg.path);
    uint64_t now = 0;
    znp_sim_connect(peer, 500, 0);
    zh_radio_init(radio, &cfg, registry, NULL, NULL);
    peer_tick(radio, peer, fd, &now, 150);
    assert(radio->stage == ZH_RADIO_MISMATCH);

    struct zh_network_config adopt = {.mode = ZH_NETWORK_ADOPT,
        .coordinator = "00124b0000000000", .extended_pan = "1234567890abcdef"};
    assert(zh_radio_network_action(radio, &adopt));
    peer_tick(radio, peer, fd, &now, 150);
    assert(radio->stage == ZH_RADIO_MISMATCH && !peer->nv_writes);

    strcpy(adopt.extended_pan, "00124b0000000000");
    assert(zh_radio_network_action(radio, &adopt));
    peer_tick(radio, peer, fd, &now, 200);
    assert(radio->stage == ZH_RADIO_READY && !peer->nv_writes && !peer->formation_requests);
    assert(zh_network_load(registry->root, "network.json", &(struct zh_network_identity){0}) == 1);

    /* Simulate a daemon interrupted after a formation was sent but before the
     * active network could be committed to its main record. */
    struct zh_network_identity pending = {.pan_id = 0x5a48, .channel = 15,
        .coordinator = "00124b0000000000", .extended_pan = "00124b0000000000"};
    assert(zh_network_store(registry->root, "network-forming.json", &pending));
    assert(!unlinkat(registry->root, "network.json", 0));
    struct zh_network_config known = {0};
    assert(zh_radio_network_action(radio, &known));
    peer_tick(radio, peer, fd, &now, 200);
    assert(radio->stage == ZH_RADIO_READY);
    assert(!peer->nv_writes && !peer->formation_requests);
    assert(zh_network_load(registry->root, "network-forming.json", &pending) == 0);

    zh_radio_close(radio);
    assert(!close(fd) && !unlink(cfg.path));
    zh_registry_close(registry);
    clean_state(directory);
    assert(!rmdir(directory));
    free(peer);
    free(radio);
    free(registry);
}

int main(void)
{
    framing();
    transactions();
    json_validation();
    simulation();
    serial_reconnect();
    physical_startup_fixture();
    adoption_fixture();
    puts("Core fixtures passed");
    return 0;
}
