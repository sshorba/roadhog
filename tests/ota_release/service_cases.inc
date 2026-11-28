static void drive_online(modem_t **modem, sms_control_t *sms, online_service_t *service)
{
    assert(service_online_modem(modem, sms, service));
    assert(*modem == &fixture_modem && uart_open && !ppp_active);
}

static void stage_over_sms(modem_t **modem, sms_control_t *sms, online_service_t *service)
{
    unsigned before = requests;
    pdu_command(sms, OWNER, "OTA CHECK", 0);
    drive_online(modem, sms, service);
    assert(requests == before + 1 && challenge.expires && sms->storage_pending);
    drive_online(modem, sms, service);
    assert(!sms->storage_pending);

    char confirm[SMS_TEXT_CAPACITY];
    snprintf(confirm, sizeof(confirm), "OTA CONFIRM %s", challenge.code);
    pdu_command(sms, OWNER, confirm, 0);
    drive_online(modem, sms, service);
    assert(requests == before + 7 && staged.install && sms->storage_pending);
    assert(touched_sectors == 3 && !selection_attempts && !restarted && !durable_size);
}

static void test_integrated_routing(modem_t **modem, sms_control_t *sms, online_service_t *service)
{
    unsigned prior = sent;
    pdu_command(sms, OTHER_USER, "OTA CHECK", 0);
    pdu_command(sms, "+15550101099", "OTA CHECK", 0);
    drive_online(modem, sms, service);
    assert(acks == 2 && sent == prior && !requests && !queued);

    pdu_command(sms, OWNER, "OTA CHECK", 0);
    drive_online(modem, sms, service);
    drive_online(modem, sms, service);
    unsigned closes_before_ack = uart_closes;
    assert(requests == 1 && challenge.expires && !sms->storage_pending);
    ota_manifest_t release = challenge.release;
    fail_ack = true;
    pdu_command(sms, OWNER, "OTA STATUS", 0);
    drive_online(modem, sms, service);
    assert(!sms->configured && sms->resume_at && sms->routing_recovery && modem_busy);
    assert(!challenge.expires && !queued && uart_closes == closes_before_ack);
    nvs_handle_t store;
    assert(ota_notification_save(&release, inactive->address, OWNER, &store) == ESP_OK);
    nvs_close(store);
    assert(durable_size && !pre_prompts);

    // An actual CNMA failure retired the previous challenge immediately.
    // Inject queued work due during the hold to independently exercise expiry.
    queued = OTA_SMS_CONFIRM;
    queued_until = esp_timer_get_time() + INT64_C(1000000);
    int input[2];
    static const char console[] = "ota check 2\nmodem inspect\n";
    assert(pipe(input) == 0 && dup2(input[0], STDIN_FILENO) == STDIN_FILENO);
    assert(close(input[0]) == 0 && write(input[1], console, sizeof(console) - 1) == sizeof(console) - 1);
    assert(close(input[1]) == 0);

    clock_adjustment += INT64_C(2000000);
    drive_online(modem, sms, service);
    assert(!queued && !staged.install && !strcmp(remote_status, "Queued OTA request expired."));
    assert(modem_busy && requests == 1 && !maintenance_calls);
    late_final = true;
    drive_online(modem, sms, service);
    assert(!modem_busy && !sms->configured && sms->resume_at);
    drive_online(modem, sms, service); // Refuse serial OTA while routing is held.
    drive_online(modem, sms, service); // Accept serial modem inspection on clean AT.
    assert(maintenance_calls == 1 && requests == 1 && uart_closes == closes_before_ack);
    assert(durable_size && !pre_prompts);

    fail_ack = false;
    clock_adjustment += INT64_C(4000000);
    drive_online(modem, sms, service);
    assert(sms->configured && !sms->resume_at && !sms->routing_recovery && !sms->storage_pending);
    assert(direct_readbacks && uart_closes == closes_before_ack && user_store_loads == 1);
    assert(!durable_size && pre_prompts == 1 && strstr(last_reply, "did not validate"));

    stage_over_sms(modem, sms, service);
    stored_cancel = true;
    inject_modem_fault = true;
    assert(!service_online_modem(modem, sms, service));
    modem_disconnected(service->lifecycle, modem, sms);
    assert(!*modem && !uart_open && !staged.install && !challenge.expires && !durable_size);
    inject_modem_fault = false;
    assert(modem_lifecycle_begin(service->lifecycle, now_ms()));
    assert(initialize_modem(service->config, modem, sms));
    modem_lifecycle_result(service->lifecycle, true, now_ms());
    assert(sms->configured && sms->storage_pending && sms->routing_recovery && user_store_loads == 1);
    assert(!strcmp(sms->owner, OWNER) && sms_sender_allowed(sms, OTHER_USER));
    drive_online(modem, sms, service);
    assert(stored_deletes == 1 && !stored_cancel && strstr(last_reply, "No pending OTA request"));
    drive_online(modem, sms, service);
    pdu_command(sms, OTHER_USER, "OTA CHECK", 0);
    prior = sent;
    drive_online(modem, sms, service);
    assert(user_store_loads == 1 && stored_deletes == 1 && sent == prior && !queued);
    assert(!sms->routing_recovery && !selection_attempts && !restarted && selected == running);
}

static void test_integrated_report(modem_t **modem, sms_control_t *sms, online_service_t *service)
{
    bool rollback = is_case("sms-integration-rollback-report");
    stage_over_sms(modem, sms, service);
    drive_online(modem, sms, service);
    assert(selected == &slot_b && selections == 1 && restarted == 1 && durable_size);

    modem_disconnected(service->lifecycle, modem, sms);
    running = selected;
    running_version = "2";
    running_state = ESP_OTA_IMG_PENDING_VERIFY;
    *service->lifecycle = (modem_lifecycle_t){.health_deadline = now_ms() + MODEM_BOOT_HEALTH_MS};
    assert(initialize_modem(service->config, modem, sms));
    modem_lifecycle_result(service->lifecycle, true, now_ms());

    fixture_registered = false;
    fixture_gnss = !rollback;
    drive_online(modem, sms, service);
    assert(durable_size && !pre_prompts);
    if (rollback) {
        assert(running_state == ESP_OTA_IMG_PENDING_VERIFY);
        clock_adjustment += INT64_C(1000) * MODEM_BOOT_HEALTH_MS;
        drive_online(modem, sms, service);
        assert(running_state == ESP_OTA_IMG_INVALID && selected == &slot_a && restarted == 2);
        modem_disconnected(service->lifecycle, modem, sms);
        running = selected;
        running_version = "1";
        running_state = ESP_OTA_IMG_VALID;
        *service->lifecycle = (modem_lifecycle_t){.health_deadline = now_ms() + MODEM_BOOT_HEALTH_MS};
        assert(initialize_modem(service->config, modem, sms));
        modem_lifecycle_result(service->lifecycle, true, now_ms());
        fixture_gnss = true;
        drive_online(modem, sms, service);
    } else {
        assert(running_state == ESP_OTA_IMG_VALID);
    }

    // Force a real signed discovery and PPP reopen before registration is sampled again.
    unsigned handoffs = uart_opens;
    unsigned before = requests;
    pdu_command(sms, OWNER, "OTA CHECK", 0);
    drive_online(modem, sms, service);
    assert(requests == before + 1 && uart_opens == handoffs + 1 && sampled_uart == handoffs);
    assert(durable_size && !pre_prompts && sms->storage_pending);
    fixture_registered = true;
    fixture_gnss = false;
    drive_online(modem, sms, service);
    assert(sampled_uart == uart_opens && durable_size && !pre_prompts);
    fixture_gnss = true;
    drive_online(modem, sms, service);
    assert(!durable_size && pre_prompts == 1);
    assert(strstr(last_reply, rollback ? "did not validate" : "Updated successfully to v2"));
    unsigned prior = sent;
    drive_online(modem, sms, service);
    assert(sent == prior && pre_prompts == 1 && selections == 1);
}

static void test_direct_delivery_during_cnma_hold(modem_t **modem, sms_control_t *sms,
                                                 online_service_t *service)
{
    bool truncated = is_case("sms-integration-cnma-truncated");
    pdu_command(sms, OWNER, "OTA CHECK", 0);
    drive_online(modem, sms, service);
    drive_online(modem, sms, service);
    assert(challenge.expires && requests == 1);
    unsigned closes = uart_closes;
    unsigned prior_replies = sent;
    unsigned prior_readbacks = direct_readbacks;
    ota_manifest_t release = challenge.release;
    nvs_handle_t store;
    assert(ota_notification_save(&release, inactive->address, OWNER, &store) == ESP_OK);
    nvs_close(store);

    fail_ack = true;
    pdu_command(sms, OWNER, "OTA STATUS", 0);
    drive_online(modem, sms, service);
    assert(!sms->configured && sms->routing_recovery && sms->resume_at && modem_busy);
    assert(!challenge.expires && !queued && durable_size && sent == prior_replies);
    unsigned after_failed_ack = acks;
    if (truncated) {
        assert(sms_control_notification(sms, "+CMT: ,40"));
        assert(sms->expected_tpdu && !sms->pending_nacks);
    } else {
        pdu_command(sms, OWNER, "OTA CANCEL", 0);
        assert(sms->pending_acks == 1 && sms->request_count == 1);
    }
    late_final = true;
    int64_t resume_at = sms->resume_at;
    clock_adjustment += INT64_C(2000000);
    drive_online(modem, sms, service);
    assert(!modem_busy && !sms->configured && sms->resume_at == resume_at);
    assert(durable_size && !pre_prompts && acks == after_failed_ack && !nacks);
    if (truncated) {
        assert(!sms->expected_tpdu && sms->pending_nacks == 1 && sms->delivery_fault);
    }
    assert(uart_closes == closes && requests == 1 && sent == prior_replies);

    fail_ack = false;
    clock_adjustment += INT64_C(4000000);
    drive_online(modem, sms, service);
    assert(sms->configured && !sms->resume_at && direct_readbacks > prior_readbacks);
    assert(acks_at_direct_restore == after_failed_ack + !truncated && nacks_at_direct_restore == truncated);
    assert(acks == after_failed_ack + !truncated && nacks == truncated);
    if (!truncated) {
        assert(sent == prior_replies + 1 && strstr(last_reply, "No pending OTA request"));
        assert(durable_size && !pre_prompts && sms->routing_recovery && sms->storage_pending);
    }
    drive_online(modem, sms, service);
    assert(!sms->routing_recovery && !sms->storage_pending && !sms->request_count && !sms->delivery_fault);
    assert(!durable_size && pre_prompts == 1 && sent == prior_replies + (truncated ? 1 : 2));
    drive_online(modem, sms, service);
    assert(sent == prior_replies + (truncated ? 1 : 2) && pre_prompts == 1);
    assert(uart_closes == closes && requests == 1 && !touched_sectors && !selections);
}

static void test_delivery_during_failed_cnma(modem_t **modem, sms_control_t *sms,
                                             online_service_t *service)
{
    unsigned closes = uart_closes;
    fail_ack = deliver_during_ack = true;
    pdu_command(sms, OWNER, "OTA STATUS", 0);
    drive_online(modem, sms, service);
    assert(!deliver_during_ack && acks == 1 && !nacks && modem_busy);
    assert(!sms->configured && sms->resume_at && sms->routing_recovery);
    assert(!sms->pending_acks && sms->pending_nacks == 1 && !sms->request_count);

    late_final = true;
    drive_online(modem, sms, service);
    assert(!modem_busy && sms->resume_at && sms->pending_nacks == 1 && !nacks);

    fail_ack = false;
    clock_adjustment += INT64_C(5100000);
    drive_online(modem, sms, service);
    assert(sms->configured && !sms->resume_at && !sms->routing_recovery && !sms->storage_pending);
    assert(acks == 1 && nacks == 1 && nacks_at_direct_restore == 1);
    assert(!sms->pending_nacks && !sms->request_count);
    drive_online(modem, sms, service);
    assert(acks == 1 && nacks == 1 && uart_closes == closes);
    assert(!sent && !requests && !queued && !challenge.expires && !staged.install && !selections);
}

static void test_diagnostic_handoff(modem_t **modem, sms_control_t *sms, online_service_t *service)
{
    bool store_at_close = is_case("sms-diagnostic-storage");
    bool unsettled = is_case("sms-diagnostic-unsettled");
    assert(!sms->storage_pending && !sms->routing_recovery);
    unsigned opens = uart_opens;
    unsigned closes = uart_closes;
    service->diagnostic_pending = true;
    deliver_at_diagnostic_close = store_at_close;
    reject_storage_readback = !store_at_close && !unsettled;
    if (unsettled) {
        boundary_delivery = sms;
    }
    drive_online(modem, sms, service);

    if (store_at_close) {
        assert(uart_closes == closes + 1 && uart_opens == opens + 1 && diagnostic_sessions == 1);
        assert(stored_status && !storage_mode && sms->storage_pending && !sent);
        assert(sampled_uart == opens && !deliver_at_diagnostic_close);
    } else {
        assert(uart_closes == closes && uart_opens == opens && !diagnostic_sessions);
        assert(!storage_mode && !stored_status && !sent);
        assert(sms->pending_acks == (unsigned)unsettled && sms->request_count == (unsigned)unsettled);
    }
    assert(!service->diagnostic_pending && !requests);
    reject_storage_readback = false;
    drive_online(modem, sms, service);
    assert(!stored_status && stored_deletes == (unsigned)store_at_close && sampled_uart == uart_opens);
    assert(generic_status_replies == (unsigned)(store_at_close || unsettled));
    assert(acks == (unsigned)unsettled && sent == generic_status_replies);
    drive_online(modem, sms, service);
    assert(sent == generic_status_replies && !sms->storage_pending && !sms->request_count && !requests);
}

static void test_integrated_service(const modem_config_t *config, sms_control_t *sms)
{
    modem_lifecycle_t lifecycle = {.health_deadline = now_ms() + MODEM_BOOT_HEALTH_MS};
    online_service_t service = {
        .lifecycle = &lifecycle, .config = config, .network_ready = true, .portal_ready = true,
    };
    ota_sms_init();
    at_ready = true;
    modem_t *modem = &fixture_modem;
    assert(initialize_modem(config, &modem, sms));
    modem_lifecycle_result(&lifecycle, true, now_ms());
    drive_online(&modem, sms, &service);
    assert(lifecycle.health_finished && sms->users_store && user_store_loads == 1);
    if (!strncmp(scenario, "sms-diagnostic-", 15)) {
        test_diagnostic_handoff(&modem, sms, &service);
    } else if (is_case("sms-integration-cnma-complete") || is_case("sms-integration-cnma-truncated")) {
        test_direct_delivery_during_cnma_hold(&modem, sms, &service);
    } else if (is_case("sms-integration-cnma-in-flight")) {
        test_delivery_during_failed_cnma(&modem, sms, &service);
    } else if (is_case("sms-integration-routing")) {
        test_integrated_routing(&modem, sms, &service);
    } else {
        test_integrated_report(&modem, sms, &service);
    }
}
