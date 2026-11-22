// Session-close scenarios for the production AFE path (2K.1 investigation, 2K.2-diag).
// Appended by scripts/tests/test_diag_2k2.py to a patched copy of afe_credit_driver.cc whose
// fake AFE gains injectable delays in its control calls. The calling thread plays the main task.
// Goodbye/idle investigation scenarios. The calling thread plays the main task.
int main(int argc, char** argv) {
    const std::string scenario = argc > 1 ? argv[1] : "close";
    AfeAudioEngine e;
    g_engine_lock = &e.ingress_lock_;
#if CONFIG_SPUC_AFE_FETCH_CREDITS
    e.credit_mode_ = true;
    e.fetch_credits_ = audio_ingress::FetchCredits(2);
#endif
    std::thread::id ingress_id;
    std::thread ingress([&] { e.IngressTask(); });
    ingress_id = ingress.get_id();
    std::thread processing([&] {
        try {
            e.ProcessingTask();
        } catch (const Stop&) {
        }
    });
    Producer producer(e);
    auto sleep_ms = [](int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); };
    // Realtime listening: voice processing on, wake word off
    // (CONFIG_WAKE_WORD_DETECTION_IN_LISTENING unset).
    ++reset_requests;
    e.EnableVoiceProcessing(true);
    sleep_ms(30);
    producer.Start();
    sleep_ms(500);
    auto before = e.GetInputDiagnostics();
    auto idle_sequence = [&](int gap_ms) {  // HandleStateChangedEvent(kDeviceStateIdle)
        ++reset_requests;
        e.EnableVoiceProcessing(false);
        if (gap_ms)
            sleep_ms(gap_ms);
        ++reset_requests;
        e.EnableWakeWordDetection(true);
    };
    auto t0 = esp_timer_get_time();
    if (scenario == "close")
        idle_sequence(0);
    else if (scenario == "close_gap300")
        idle_sequence(300);
    else if (scenario == "main_delay300") {
        sleep_ms(300);
        idle_sequence(0);
    } else if (scenario == "wn300") {
        afe.wn_delay_ms = 300;
        idle_sequence(0);
    } else if (scenario == "aec300") {
        afe.aec_delay_ms = 300;
        idle_sequence(0);
    } else if (scenario == "reset300") {
        afe.reset_delay_ms = 300;
        idle_sequence(0);
    } else if (scenario == "consumer300") {
        e.stall_ms = 300;
        sleep_ms(40);
        idle_sequence(0);
    } else if (scenario == "feed300") {
        afe.feed_spike_ms = 300;
    } else if (scenario == "toggles") {
        for (int i = 0; i < 5; ++i) {
            idle_sequence(0);
            sleep_ms(20);
            ++reset_requests;
            e.EnableWakeWordDetection(false);
            e.EnableVoiceProcessing(true);
            sleep_ms(20);
        }
        idle_sequence(0);
    } else if (scenario == "aecstate") {  // UpdateAecState storm from another task
        for (int i = 0; i < 30; ++i) {
            e.UpdateAecState();
            sleep_ms(5);
        }
    }
    auto call_us = esp_timer_get_time() - t0;
    sleep_ms(900);
    producer.Pause();
    sleep_ms(200);
    g_stop = true;
    e.ingress_stop_ = true;
    ingress.join();
    processing.join();
    auto d = e.GetInputDiagnostics();
    double ingress_wait_max = 0;
    {
        std::lock_guard l(delay_mutex);
        ingress_wait_max = delay_runs[ingress_id].max_ms;
    }
    std::printf(
        "scenario=%s mmr_accepted=%u mmr_drop=%u mmr_expired=%u mmr_rejected=%u mmr_flushed=%u "
        "mmr_max=%u ingress_wait_max_ms=%d main_call_us=%lld feeds=%d accepted=%d rejected=%d "
        "written=%d cleared=%d results=%d vendor_warnings=%d wn_on=%d aec_on=%d resets=%d "
        "old_epoch_processed=%d lock_violations=%d own_warnings=%d drop_in_window=%u",
        scenario.c_str(), d.accepted, d.dropped, d.expired, d.rejected, d.flushed, d.high_water,
        int(ingress_wait_max), (long long)call_us, afe.feeds.load(), afe.accepted.load(),
        afe.rejected.load(), afe.written.load(), afe.cleared.load(), e.results.load(),
        afe.vendor_warnings.load(), afe.wn_on.load(), afe.aec_on.load(), afe.resets.load(),
        e.old_epoch_processed.load(), lock_violations.load(), own_warnings.load(),
        d.dropped - before.dropped);
#if CONFIG_SPUC_AFE_FETCH_CREDITS
    std::printf(" c_timeouts=%u c_invalidated=%u c_stale=%u", d.fetch_timeouts, d.fetch_invalidated,
                d.fetch_stale);
#endif
#if CONFIG_SPUC_DIAG_2K2
    {
        auto wait = diag2k2::g.ingress_wait.Take();
        auto controls = diag2k2::g.controls.Take();
        auto reset = diag2k2::g.reset.Take();
        auto voice = diag2k2::g.voice.Take();
        auto feed = diag2k2::g.ingress_feed.Take();
        auto clat = diag2k2::g.controls_latency.Take();
        auto rlat = diag2k2::g.reset_latency.Take();
        auto drop = diag2k2::g.mmr_drop.Take();
        auto inactive = diag2k2::g.afe_inactive.Take();
        auto lock = diag2k2::g.ingress_lock.Take();
        auto gap = diag2k2::g.ingress_gap.Take();
        std::printf(
            " d_wait_max=%u d_wait_reason=%u d_ctl_max=%u d_rst_max=%u d_voice_max=%u "
            "d_feed_max=%u d_clat_max=%u d_rlat_max=%u d_drop=%u d_drop_hits=%u d_inact_max=%u "
            "d_lock_max=%u d_gap_max=%u",
            wait.value, wait.aux, controls.value, reset.value, voice.value, feed.value, clat.value,
            rlat.value, drop.count, drop.hits, inactive.value, lock.value, gap.value);
    }
#endif
    std::printf("\n");
    return 0;
}
