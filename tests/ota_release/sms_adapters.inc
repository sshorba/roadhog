/* Model the SMS submission and durable journal around real loopback TLS. */
#define OWNER "+15550101001"
#define OTHER_USER "+15550101002"
static char last_reply[SMS_TEXT_CAPACITY];
static unsigned sent, restarted, acks, reply_requires_ack;
static bool fail_send, fail_commit, fail_erase, fail_quiesce, cut_before_submit;
static unsigned user_store_loads;
static const char *provisioning_owner(void) { return OWNER; }
static void sms_users_lock_init(void) {}
static bool sms_users_load(sms_control_t *sms)
{
    assert(!sms->users_store);
    ++user_store_loads;
    sms->users_store = 17;
    strcpy(sms->users[0], OTHER_USER);
    return true;
}

static uint8_t nvs_durable[128], nvs_uncommitted[128];
static size_t durable_size, uncommitted_size;

typedef int nvs_handle_t;
enum { NVS_READONLY, NVS_READWRITE };

static esp_err_t nvs_open(const char *name, int mode, nvs_handle_t *store)
{
    assert(!strcmp(name, "sms_ota"));
    *store = mode;
    memcpy(nvs_uncommitted, nvs_durable, durable_size);
    uncommitted_size = durable_size;
    return ESP_OK;
}

static esp_err_t nvs_get_blob(nvs_handle_t store, const char *key, void *data, size_t *size)
{
    assert((store == NVS_READONLY || store == NVS_READWRITE) && !strcmp(key, "pending_v1"));
    if (!durable_size) {
        return ESP_ERR_NVS_NOT_FOUND;
    }
    assert(*size >= durable_size);
    *size = durable_size;
    memcpy(data, nvs_durable, durable_size);
    return ESP_OK;
}

static esp_err_t nvs_set_blob(nvs_handle_t store, const char *key, const void *data, size_t size)
{
    assert(store == NVS_READWRITE && !strcmp(key, "pending_v1") && size <= sizeof(nvs_uncommitted));
    if (is_case("sms-nvs-set-failed")) {
        return ESP_ERR_FLASH_OP_FAIL;
    }
    memcpy(nvs_uncommitted, data, size);
    uncommitted_size = size;
    return ESP_OK;
}

static esp_err_t nvs_erase_key(nvs_handle_t store, const char *key)
{
    assert(store == NVS_READWRITE && !strcmp(key, "pending_v1"));
    if (fail_erase) {
        return ESP_ERR_FLASH_OP_FAIL;
    }
    uncommitted_size = 0;
    return ESP_OK;
}

static esp_err_t nvs_commit(nvs_handle_t store)
{
    assert(store == NVS_READWRITE);
    if (fail_commit) {
        return ESP_ERR_FLASH_OP_FAIL;
    }
    memcpy(nvs_durable, nvs_uncommitted, uncommitted_size);
    durable_size = uncommitted_size;
    return ESP_OK;
}

static void nvs_close(nvs_handle_t store)
{
    assert(store == NVS_READONLY || store == NVS_READWRITE);
}

typedef esp_err_t (*modem_sms_claim_fn)(void *);
static bool reject_prompt, missing_sms_final;
static unsigned pre_prompts, editor_aborts;
static esp_err_t sms_control_send_claimed(modem_t *modem, const char *number, const char *message,
                                         modem_sms_claim_fn claim, void *context)
{
    assert(modem == &fixture_modem && !ppp_active && uart_open && strlen(message) < sizeof(last_reply));
    assert(!strcmp(number, OWNER) && acks >= reply_requires_ack);
    if (claim) {
        if (!strncmp(scenario, "sms-integration-", 16)) {
            assert(sampled_uart == uart_opens && sampled_registered && sampled_gnss);
        }
        ++pre_prompts;
        if (reject_prompt) {
            assert(durable_size);
            return ESP_FAIL;
        }
        esp_err_t error = claim(context);
        if (error != ESP_OK) {
            ++editor_aborts;
            return error;
        }
        assert(!durable_size);
    }
    if (cut_before_submit) {
        return ESP_FAIL;
    }
    strcpy(last_reply, message);
    ++sent;
    return fail_send || missing_sms_final ? ESP_FAIL : ESP_OK;
}

static esp_err_t sms_control_send(modem_t *modem, const char *number, const char *message)
{
    return sms_control_send_claimed(modem, number, message, NULL, NULL);
}

static void esp_restart(void)
{
    assert(selected != running && durable_size && !ppp_active && at_ready && sms_ready);
    if (running_state == ESP_OTA_IMG_INVALID) {
        assert(is_case("sms-integration-rollback-report"));
    } else {
        assert(storage_mode && gps_ready);
    }
    if (is_case("sms-late-cancel")) {
        stored_cancel = true;
    }
    ++restarted;
}

typedef int mbedtls_svc_key_id_t;
#define PSA_KEY_TYPE_HMAC 20
#define PSA_KEY_USAGE_SIGN_MESSAGE 21
#define PSA_ALG_HMAC(alg) ((alg) + 22)
static uint8_t hmac_seed[32];

static void bootloader_random_enable(void) {}
static void bootloader_random_disable(void) {}

static void esp_fill_random(void *bytes, size_t length)
{
    memset(bytes, 0x55, length);
}

static void mbedtls_platform_zeroize(void *bytes, size_t length)
{
    OPENSSL_cleanse(bytes, length);
}

static void psa_set_key_type(psa_key_attributes_t *attributes, int type)
{
    assert(!*attributes && type == PSA_KEY_TYPE_HMAC);
}

static void psa_set_key_usage_flags(psa_key_attributes_t *attributes, int flags)
{
    assert(!*attributes && flags == PSA_KEY_USAGE_SIGN_MESSAGE);
}

static void psa_set_key_algorithm(psa_key_attributes_t *attributes, int algorithm)
{
    assert(!*attributes && algorithm == PSA_ALG_HMAC(PSA_ALG_SHA_256));
}

static int psa_import_key(const psa_key_attributes_t *attributes, const uint8_t *key,
                          size_t size, mbedtls_svc_key_id_t *id)
{
    assert(!*attributes && size == sizeof(hmac_seed));
    memcpy(hmac_seed, key, size);
    *id = 1;
    return PSA_SUCCESS;
}

static int psa_mac_compute(mbedtls_svc_key_id_t id, int algorithm, const uint8_t *message,
                           size_t size, uint8_t *out, size_t capacity, size_t *out_size)
{
    assert(id == 1 && algorithm == PSA_ALG_HMAC(PSA_ALG_SHA_256) && capacity >= 32);
    unsigned length;
    assert(HMAC(EVP_sha256(), hmac_seed, sizeof(hmac_seed), message, size, out, &length));
    *out_size = length;
    return PSA_SUCCESS;
}

#define CONFIG_ROADHOG_SMS_CONTROL 1
enum { MAX_PDU_BYTES = 190 };
static const char hex[] = "0123456789ABCDEF";
static const char *SMS_TAG = "sms";
static bool fail_ack, fail_nack, deliver_during_ack;
static unsigned nacks, forbidden_cnmi, generic_status_replies;
static unsigned acks_at_direct_restore, nacks_at_direct_restore;

static bool command_ok(modem_t *modem, const char *command)
{
    assert(modem == &fixture_modem && !ppp_active);
    if (modem_busy) {
        return false;
    }
    if (!strcmp(command, "ATE0") || !strcmp(command, "AT+CMGF=0") || !strcmp(command, "AT+CSMS=1")) {
        return true;
    }
    if (!strcmp(command, "AT+CNMI=2,2,0,0,0")) {
        assert(at_ready);
        storage_mode = false;
        storage_verified = false;
        acks_at_direct_restore = acks;
        nacks_at_direct_restore = nacks;
        routing_reset = false;
        sms_ready = !is_case("sms-failure") && !(is_case("sms-resume-failed") && touched_sectors);
        if (resume_delivery && touched_sectors) {
            pdu_command(resume_delivery, OWNER, "OTA CANCEL", 0);
            resume_delivery = NULL;
        }
        return sms_ready;
    }
    if (!strcmp(command, "AT+CNMI=0,2,0,0,0")) {
        ++forbidden_cnmi;
        return false;
    }
    if (!strcmp(command, "AT+CNMI=0,1,0,0,0")) {
        if (fail_quiesce) {
            return false;
        }
        ++storage_modes;
        storage_mode = true;
        return true;
    }
    if (!strcmp(command, "AT+CPMS=\"ME\",\"ME\",\"ME\"")) {
        return true;
    }
    if (!strcmp(command, "AT+CMGD=3")) {
        assert(stored_status && storage_mode);
        if (fail_delete) {
            return false;
        }
        stored_status = false;
        ++stored_deletes;
        return true;
    }
    if (!strcmp(command, "AT+CMGD=4")) {
        assert(stored_cancel && storage_mode);
        stored_cancel = false;
        ++stored_deletes;
        if (is_case("sms-cancel-delete-late")) {
            modem_busy = true;
            return false;
        }
        return true;
    }
    if (!strcmp(command, "AT+CNMA=2")) {
        ++nacks;
        if (fail_nack) {
            routing_reset = modem_busy = true;
        }
        return !fail_nack;
    }
    assert(!strcmp(command, "AT+CNMA"));
    ++acks;
    if (deliver_during_ack) {
        assert(fail_ack && fixture_sms->configured && !fixture_sms->resume_at);
        assert(fixture_sms->request_count == 1 && !fixture_sms->pending_acks);
        deliver_during_ack = false;
        pdu_command(fixture_sms, OWNER, "OTA CHECK", 0);
        assert(fixture_sms->request_count == 2 && fixture_sms->pending_acks == 1);
        routing_reset = modem_busy = true;
    }
    if (fail_ack && (is_case("sms-cnma-ack-recovery") || is_case("sms-integration-routing") ||
                     is_case("sms-integration-cnma-complete") || is_case("sms-integration-cnma-truncated"))) {
        routing_reset = modem_busy = true;
    }
    return !fail_ack;
}

static bool sms_sender_allowed(const sms_control_t *sms, const char *sender)
{
    return !strcmp(sms->owner, sender) ||
           !strcmp(sender, sms->users_store ? sms->users[0] : OTHER_USER);
}

static void sms_command_reply(sms_control_t *sms, modem_t *modem, const sms_request_t *request,
                              char reply[SMS_TEXT_CAPACITY])
{
    assert(sms_sender_allowed(sms, request->sender) && modem == &fixture_modem);
    assert(!strncmp(scenario, "sms-diagnostic-", 15) && !strcmp(request->text, "STATUS"));
    ++generic_status_replies;
    strcpy(reply, "ONLINE");
}
