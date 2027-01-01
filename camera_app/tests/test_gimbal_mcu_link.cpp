// Parameter queue, retries, freshness and web lease rules against a small MCU model.
#include "../src/protocol/manual_control.cpp"
#include <assert.h>
#include <stdio.h>

static ca_gimbal_mcu_link link_state;
static unsigned rate_commands, neutral_commands;
ca_gimbal_mcu_link *ca_backend_gimbal_mcu(ca_backend *) { return &link_state; }
int ca_backend_send_gimbal_mcu(void *, uint8_t, const uint8_t *, size_t) { return 0; }
bool ca_mavlink_server_survey_owns_gimbal(const ca_mavlink_server *) { return false; }
void ca_mavlink_server_suspend_gimbal(ca_mavlink_server *) {}
bool ca_backend_gimbal_attitude(const ca_backend *, ca_gimbal_attitude *) { return false; }
int ca_backend_set_gimbal_rates(ca_backend *, float, float) { rate_commands++; return 0; }
int ca_backend_set_gimbal_neutral(ca_backend *) { neutral_commands++; return 0; }
int ca_backend_set_zoom(ca_backend *, float) { return 0; }
void ca_log(const char *, ...) {}
static ca_config settings{};
const ca_config *ca_media_settings(const ca_media *) { return &settings; }
float ca_media_zoom(const ca_media *) { return 1; }
int ca_media_capture_photo(ca_media *, ca_photo_scope) { return 0; }
int ca_media_set_recording(ca_media *, bool) { return 0; }

struct mcu {
    ca_gimbal_mcu_link *link;
    uint64_t now = 1000;
    float stored = 10;
    unsigned sent = 0, writes = 0, lose = 0;
    bool deaf = false, corrupt = false;
    uint8_t boot = 9;
    unsigned disarms = 0;
    uint8_t result = APCAM_GMCU_STORED;
    uint32_t last = 0;
    apcam_gmcu_ipc reply{};
    unsigned replies = 0;
    uint8_t pending[64], pending_command = 0;
    size_t pending_length = 0;
};
static uint8_t flags;  // 0 as from the first firmware
static void status(mcu &m, uint8_t state = APCAM_GMCU_ACTIVE, uint8_t owner = 0)
{
    uint8_t p[APCAM_GMCU_STATUS_SIZE] = {APCAM_GMCU_LAYOUT, state, 0, owner, 1, 1, 0, flags};
    p[12] = m.boot;
    memcpy(p + 20, "v1\x01", 3);
    m.link->receive(APCAM_GMCU_STATUS, p, sizeof(p), m.now);
}
static int mcu_send(void *opaque, uint8_t command, const uint8_t *p, size_t length)
{
    mcu &m = *static_cast<mcu *>(opaque);
    m.sent++;
    if (m.deaf) return 0;
    uint8_t *out = m.pending;
    memset(out, 0, sizeof(m.pending));
    if (command == APCAM_GMCU_PARAM_READ) {
        assert(length == APCAM_GMCU_READ_SIZE);
        out[0] = p[0];
        const bool found = p[0] == 0 || !strcmp((const char *)p + 1, "rate");
        memcpy(out + 1, found ? "rate" : (const char *)p + 1, found ? 4 : strlen((const char *)p + 1));
        out[17] = found ? 0 : 255;
        out[18] = 1;
        apcam_gmcu_put_float(out + 19, m.corrupt ? 11 : m.stored);
        apcam_gmcu_put_float(out + 23, 5);
        apcam_gmcu_put_float(out + 27, 60);
        m.pending_length = APCAM_GMCU_READ_REPLY_SIZE;
    } else if (command == APCAM_GMCU_DISARM) {
        assert(length == APCAM_GMCU_DISARM_SIZE);
        memcpy(out, p, 4);
        out[4] = m.boot;
        out[8] = p[4] != m.boot;
        m.disarms += !out[8];
        m.pending_length = APCAM_GMCU_DISARM_REPLY_SIZE;
    } else {
        assert(command == APCAM_GMCU_PARAM_WRITE && length == APCAM_GMCU_WRITE_SIZE);
        memcpy(out, p, 20);
        if (m.last != apcam_gmcu_get_u32(p) && m.result == APCAM_GMCU_STORED) {
            m.stored = apcam_gmcu_get_float(p + 20);
            m.writes++;
            m.last = apcam_gmcu_get_u32(p);
        }
        out[20] = m.result;
        m.pending_length = APCAM_GMCU_WRITE_REPLY_SIZE;
    }
    m.pending_command = command;
    if (m.lose) { m.lose--; m.pending_length = 0; }
    return 0;
}
static void done(void *opaque, const sockaddr_in &, const apcam_gmcu_ipc &reply)
{
    mcu &m = *static_cast<mcu *>(opaque);
    m.reply = reply;
    m.replies++;
}
static void run(mcu &m, unsigned ms, bool alive = true, bool pose = true)
{
    for (const uint64_t end = m.now + ms; m.now < end; m.now += 10) {
        if (alive) status(m);
        m.link->update(m.now, pose, mcu_send, &m, done, &m);
        if (m.pending_length) {
            m.link->receive(m.pending_command, m.pending, m.pending_length, m.now);
            m.pending_length = 0;
        }
    }
}
static apcam_gmcu_ipc write_request(uint32_t request, float value, const char *name = "rate")
{
    apcam_gmcu_ipc ipc{};
    ipc.magic = APCAM_GMCU_IPC_MAGIC;
    ipc.action = APCAM_GMCU_IPC_WRITE;
    ipc.request = request;
    ipc.value = value;
    strncpy(ipc.param.name, name, APCAM_GMCU_NAME);
    return ipc;
}
static int exchange(mcu &m, const apcam_gmcu_ipc &ipc, unsigned ms = 3000, bool alive = true)
{
    const unsigned before = m.replies;
    const int result = m.link->submit(ipc, {}, m.now);
    if (result) return result;
    run(m, ms, alive);
    assert(m.replies == before + 1);
    return m.reply.result;
}

static void test_parameters()
{
    ca_gimbal_mcu_link link;
    mcu m; m.link = &link;
    // Stock firmware: refused here, and nothing reaches the MCU.
    assert(link.submit(write_request(1, 20), {}, m.now) == -ENODEV);
    run(m, 500, false);
    assert(!m.sent && link.age(m.now) == UINT32_MAX && link.motion_error(m.now) == 0);
    status(m);
    assert(!strcmp(link.status().version, "v1?"));

    assert(exchange(m, write_request(1, 20)) == 0 && m.stored == 20 && m.writes == 1 && !m.reply.unchanged);
    assert(m.reply.param.value == 20 && m.reply.param.maximum == 60);
    const unsigned sent = m.sent;
    assert(exchange(m, write_request(1, 20)) == 0 && m.reply.unchanged && m.sent == sent);
    assert(exchange(m, write_request(1, 30)) == -EEXIST && m.stored == 20);
    // A later change must survive a delayed retry of the first one.
    assert(exchange(m, write_request(2, 30)) == 0 && exchange(m, write_request(1, 20)) == 0 && m.stored == 30);
    assert(exchange(m, write_request(3, 30)) == 0 && m.reply.unchanged && m.writes == 2);

    assert(exchange(m, write_request(4, 61)) == -ERANGE && exchange(m, write_request(5, 4)) == -ERANGE);
    assert(exchange(m, write_request(6, 20, "other")) == -ENOENT);
    assert(exchange(m, write_request(0, 20)) == -EINVAL && exchange(m, write_request(7, NAN)) == -EINVAL);
    assert(m.stored == 30 && m.writes == 2);

    // Lost reply: the same request number is repeated and stored once.
    apcam_gmcu_ipc ipc = write_request(8, 40);
    assert(link.submit(ipc, {}, m.now) == 0);
    run(m, 10);
    m.lose = 1;
    run(m, 1000);
    assert(m.reply.request == 8 && m.reply.result == 0 && m.stored == 40 && m.writes == 3);

    m.result = APCAM_GMCU_STORAGE;
    assert(exchange(m, write_request(9, 50)) == -EIO && m.stored == 40);
    m.result = APCAM_GMCU_BUSY;
    assert(exchange(m, write_request(10, 50)) == -EBUSY && m.stored == 40);
    m.result = APCAM_GMCU_STORED;
    // The device did not keep the value: never reported as saved.
    m.corrupt = true;
    assert(exchange(m, write_request(11, 50)) == -EIO && m.reply.param.value == 11);
    m.corrupt = false;
    m.deaf = true;
    assert(exchange(m, write_request(12, 20)) == -ETIMEDOUT);
    m.deaf = false;

    // A full queue is refused. Each accepted request is answered once.
    ipc = {}; ipc.magic = APCAM_GMCU_IPC_MAGIC; ipc.action = APCAM_GMCU_IPC_READ;
    const unsigned before = m.replies;
    for (unsigned i = 0; i < 8; i++) assert(link.submit(ipc, {}, m.now) == 0);
    assert(link.submit(ipc, {}, m.now) == -EBUSY);
    run(m, 1000);
    assert(m.replies == before + 8 && m.reply.result == 0 && m.reply.param.value == m.stored);

    // Stale status stops parameter traffic. Without a pose it stays stale.
    run(m, 1500, false);
    assert(!link.fresh(m.now) && link.known() && link.motion_error(m.now) == -ENOTCONN);
    const unsigned quiet = m.sent;
    assert(link.submit(ipc, {}, m.now) == -ENOTCONN);
    run(m, 20000, false, false);
    assert(link.known() && m.sent == quiet);
    // Stock firmware installed meanwhile: pose but no STATUS.
    run(m, 20, false, true);
    assert(!link.known() && link.motion_error(m.now) == 0);
    status(m);
    assert(link.fresh(m.now));
    uint8_t good[APCAM_GMCU_STATUS_SIZE + 5] = {APCAM_GMCU_LAYOUT, APCAM_GMCU_ACTIVE};
    link.receive(APCAM_GMCU_STATUS, good, APCAM_GMCU_STATUS_SIZE, m.now);
    assert(link.status().state == APCAM_GMCU_ACTIVE);
    good[1] = APCAM_GMCU_FAULT;
    link.receive(APCAM_GMCU_STATUS, good, sizeof(good), m.now);
    link.receive(APCAM_GMCU_STATUS, good, APCAM_GMCU_STATUS_SIZE - 1, m.now);
    uint8_t bad[APCAM_GMCU_STATUS_SIZE] = {2, APCAM_GMCU_FAULT};
    link.receive(APCAM_GMCU_STATUS, bad, sizeof(bad), m.now);
    link.receive(APCAM_GMCU_STATUS, bad, 3, m.now);
    assert(link.status().state == APCAM_GMCU_ACTIVE);
}

// One answer for each 64, with the MCU's boot_id. Nothing to an MCU that never sends it.
static void test_health()
{
    struct sent { unsigned count; uint8_t command, payload[8]; size_t length; } out{};
    const auto send = [](void *opaque, uint8_t command, const uint8_t *p, size_t length) {
        sent &s = *static_cast<sent *>(opaque);
        assert(length <= sizeof(s.payload));
        s.count++; s.command = command; s.length = length;
        memcpy(s.payload, p, length);
        return 0;
    };
    ca_gimbal_mcu_link link;
    mcu m; m.link = &link;
    status(m);
    link.update(m.now, true, send, &out, nullptr, nullptr);
    assert(!out.count && !link.health().uncalibrated);
    uint8_t p[APCAM_GMCU_HEALTH_SIZE] = {APCAM_GMCU_LAYOUT, 1, 2, 3, 0, 5, APCAM_GMCU_HORIZON_DEGRADED, 9, 8, 7, 6};
    link.receive(APCAM_GMCU_HEALTH, p, sizeof(p) - 1, m.now);
    p[0] = 2;
    link.receive(APCAM_GMCU_HEALTH, p, sizeof(p), m.now);
    link.update(m.now, true, send, &out, nullptr, nullptr);
    assert(!out.count);
    p[0] = APCAM_GMCU_LAYOUT;
    link.receive(APCAM_GMCU_HEALTH, p, sizeof(p), m.now);
    link.update(m.now, true, send, &out, nullptr, nullptr);
    link.update(m.now, true, send, &out, nullptr, nullptr);
    assert(out.count == 1 && out.command == APCAM_GMCU_HEALTH && out.length == APCAM_GMCU_HEALTH_ANSWER_SIZE);
    assert(!memcmp(out.payload, p + 7, 4) && link.health().boot_id == 0x06070809);
    assert(link.health().link_health[APCAM_GMCU_LINK_ADC] == APCAM_GMCU_HEALTH_FAILED && link.health().uncalibrated == 5);
    // For the gimbal's heartbeat: only while it is known and fresh.
    assert(link.critical(m.now) && !link.critical(m.now + 60000));
    p[6] = 0;
    link.receive(APCAM_GMCU_HEALTH, p, sizeof(p), m.now);
    assert(!link.critical(m.now));
    status(m, APCAM_GMCU_FAULT);
    assert(link.critical(m.now));
    // Motors off until the power is cycled: no web motion, and its own reason.
    status(m, APCAM_GMCU_READY);
    p[6] = APCAM_GMCU_MOTORS_LATCHED;
    link.receive(APCAM_GMCU_HEALTH, p, sizeof(p), m.now);
    assert(link.latched(m.now) && link.motion_error(m.now) == -ECANCELED && !link.critical(m.now));
}

static void test_flags()
{
    ca_gimbal_mcu_link link;
    mcu m; m.link = &link;
    apcam_gmcu_ipc disarm{};
    disarm.action = APCAM_GMCU_IPC_DISARM;
    // The first firmware has neither the command nor the flags.
    flags = 0;
    status(m, APCAM_GMCU_ACTIVE, APCAM_GMCU_OWNER_VEHICLE);
    assert(link.submit(disarm, {}, m.now) == -EOPNOTSUPP && link.owned_elsewhere(m.now));
    assert(link.motion_error(m.now) == -EPERM);
    flags = APCAM_GMCU_HAS_DISARM | APCAM_GMCU_CONTROL_FREE;
    status(m, APCAM_GMCU_ACTIVE, APCAM_GMCU_OWNER_VEHICLE);
    assert(!link.owned_elsewhere(m.now) && link.motion_error(m.now) == 0);

    // Sent at once although a parameter request is waiting, and repeated until confirmed.
    m.deaf = true;
    assert(link.submit(write_request(1, 20), {}, m.now) == 0);
    run(m, 20);
    m.deaf = false;
    m.lose = 1;
    assert(link.submit(disarm, {}, m.now) == 0);
    run(m, 20);
    assert(m.disarms == 1 && !m.replies);
    run(m, 1000);
    // (the model keeps one answer, so one sent in the same step as another may be lost)
    assert(m.disarms >= 2 && m.replies == 2 && m.stored == 20);
    const unsigned disarms = m.disarms;
    // The MCU restarted: its refusal is not a success, and the next try has the new boot_id.
    m.boot = 10;
    assert(link.submit(disarm, {}, m.now) == 0);
    link.update(m.now, true, mcu_send, &m, done, &m);
    link.receive(m.pending_command, m.pending, m.pending_length, m.now);
    m.pending_length = 0;
    assert(m.disarms == disarms);
    run(m, 1000);
    assert(m.disarms == disarms + 1 && m.replies == 3 && m.reply.result == 0);
    m.deaf = true;
    assert(exchange(m, disarm) == -ETIMEDOUT);
    m.deaf = false;

    // A value that is in use but not in storage is written, not reported as saved.
    const unsigned writes = m.writes;
    assert(exchange(m, write_request(2, 20)) == 0 && m.reply.unchanged && m.writes == writes);
    flags |= APCAM_GMCU_UNSAVED;
    assert(exchange(m, write_request(3, 20)) == 0 && !m.reply.unchanged && m.writes == writes + 1);
    // Another application, with the same client number, is not taken for a repeat.
    ca_gimbal_mcu_link restarted;
    m.link = &restarted;
    status(m);
    assert(exchange(m, write_request(3, 30)) == 0 && m.stored == 30 && m.writes == writes + 2);
    flags = 0;
}

static void test_lease()
{
    mcu m; m.link = &link_state;
    ca_manual_control c{}; c.fd = -1;
    apcam_manual_packet p{};
    const auto send = [&](apcam_manual_action action, uint32_t sequence = 0) {
        apcam_manual_packet packet = p;
        packet.action = action;
        packet.value = action == APCAM_MANUAL_ZOOM ? 2 : 30;
        packet.sequence = sequence;
        const int result = command(&c, &packet);
        if (action == APCAM_MANUAL_ACQUIRE && !result) p = packet;
        return result;
    };
    // Stock: nothing known about the MCU, so nothing is refused.
    assert(send(APCAM_MANUAL_ACQUIRE) == 0 && send(APCAM_MANUAL_RIGHT, 1) == 0);
    assert(send(APCAM_MANUAL_RELEASE) == 0);

    m.now = now_ms();
    status(m, APCAM_GMCU_ACTIVE, APCAM_GMCU_OWNER_VEHICLE);
    rate_commands = 0;
    assert(send(APCAM_MANUAL_ACQUIRE) == -EPERM && !rate_commands && !c.active);
    status(m, APCAM_GMCU_FAULT);
    assert(send(APCAM_MANUAL_ACQUIRE) == 0);
    rate_commands = 0;
    assert(send(APCAM_MANUAL_RIGHT, 1) == -EAGAIN && send(APCAM_MANUAL_CENTER, 2) == -EAGAIN);
    assert(!rate_commands && !neutral_commands && send(APCAM_MANUAL_ZOOM) == 0);
    assert(send(APCAM_MANUAL_STOP, 3) == 0 && rate_commands == 1);
    status(m);
    // A retry repeats the first answer, never the motion.
    assert(send(APCAM_MANUAL_CENTER, 2) == 0 && !neutral_commands);
    assert(send(APCAM_MANUAL_CENTER, 4) == 0 && neutral_commands == 1);
    assert(send(APCAM_MANUAL_CENTER, 4) == 0 && neutral_commands == 1);
    status(m, APCAM_GMCU_READY);
    assert(send(APCAM_MANUAL_CENTER, 5) == -EAGAIN);
    status(m);
    assert(send(APCAM_MANUAL_CENTER, 5) == -EAGAIN && neutral_commands == 1);
    // Takeover ends the lease without a command against the new owner.
    assert(send(APCAM_MANUAL_RIGHT, 6) == 0 && c.stop_ms);
    rate_commands = 0;
    status(m, APCAM_GMCU_ACTIVE, APCAM_GMCU_OWNER_VEHICLE);
    ca_manual_control_update(&c);
    assert(!c.active && !c.stop_ms && !rate_commands && send(APCAM_MANUAL_RENEW) == -EACCES);
}

int main()
{
    test_parameters();
    test_flags();
    test_health();
    test_lease();
    puts("PASS gimbal MCU settings, retries, freshness and web lease");
}
