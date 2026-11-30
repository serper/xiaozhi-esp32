#ifndef MQTT_PROTOCOL_H
#define MQTT_PROTOCOL_H

#include <esp_timer.h>
#include <cJSON.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <mqtt.h>
#include <psa/crypto.h>
#include <udp.h>
#include "protocol.h"
#include "receive_gate.h"
#include "udp_probe.h"

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#if CONFIG_SPUC_DIAG_2K2
#include "audio/diag_2k2.h"
#endif

#define MQTT_PING_INTERVAL_SECONDS 90
#define MQTT_RECONNECT_INTERVAL_MS 60000
// Longest time the destructor waits for UDP receive sections that are using the protocol.
// They only take short locks and do bounded work; exceeding it means a deadlock or a
// starved task, and the destructor then fail-stops instead of freeing the object.
#define MQTT_RX_GATE_CLOSE_WAIT_MS 2000

#define MQTT_PROTOCOL_SERVER_HELLO_EVENT (1 << 0)

class MqttProtocol : public Protocol {
public:
    MqttProtocol();
    ~MqttProtocol();

    bool Start() override;
    bool SendAudio(std::unique_ptr<AudioStreamPacket> packet) override;
    bool OpenAudioChannel() override;
    void CloseAudioChannel(bool send_goodbye = true) override;
    bool IsAudioChannelOpened() const override;
    void ProcessPending() override;

private:
    // Alive flag for safe scheduled callbacks - set to false in destructor
    std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);

    EventGroupHandle_t event_group_handle_;
#if CONFIG_SPUC_DIAG_2K2
    diag2k2::UdpRx diag_rx_;  // written only by the current UDP receive task
#endif

    std::string publish_topic_;

    mutable std::mutex channel_mutex_;
    std::mutex crypto_mutex_;
    std::unique_ptr<Mqtt> mqtt_;
    // Shared so SendAudio() can hold a reference and call Send() without
    // holding channel_mutex_; the UDP receive callback (run on the modem's
    // AT event task) also needs that mutex, so holding it across a blocking
    // Send() would stall AT response parsing and cause spurious timeouts.
    std::shared_ptr<Udp> udp_;
    // UDP receive callbacks reach this object only through the gate (they never capture
    // this); the destructor closes it, so a callback that outlives the protocol is harmless.
    const std::shared_ptr<ReceiveGate<MqttProtocol>> rx_gate_ =
        std::make_shared<ReceiveGate<MqttProtocol>>(this);
    // Main task only. Disconnected sockets whose receive callback may still be running:
    // kept until CallbacksQuiesced(), and no new channel opens meanwhile, so callbacks of
    // two channel generations never run at the same time.
    std::vector<std::shared_ptr<Udp>> retired_udp_;
    psa_key_id_t aes_key_id_ = PSA_KEY_ID_NULL;
    std::string aes_nonce_;
    std::string udp_server_;
    int udp_port_;
    uint32_t local_sequence_;
    uint32_t remote_sequence_;
    esp_timer_handle_t reconnect_timer_;

    struct ProbeChannel {
        explicit ProbeChannel(const uint8_t* ssrc) : probe(ssrc) {}
        ~ProbeChannel() {
            if (key != PSA_KEY_ID_NULL) {
                psa_destroy_key(key);
            }
        }
        UdpProbe probe;
        psa_key_id_t key = PSA_KEY_ID_NULL;
        std::atomic<bool> receiving_pong{false};
    };
    std::shared_ptr<ProbeChannel> probe_channel_;
    uint64_t channel_generation_ = 0;
    esp_timer_handle_t probe_timer_ = nullptr;
    std::atomic<bool> awaiting_hello_{false};
    std::atomic<bool> hello_valid_{false};

    void ArmProbeTimer(int64_t due);
    void ReleaseUdp(std::shared_ptr<Udp> udp);
    bool RetiredUdpQuiesced();
    void ReceivePong(const std::shared_ptr<ProbeChannel>& channel, const std::string& data);
    // UDP receive task, inside rx_gate_. Returns the packet for the incoming-audio sink,
    // which the caller runs outside the gate.
    std::unique_ptr<AudioStreamPacket> HandleUdpMessage(uint64_t generation,
                                                        const std::shared_ptr<ProbeChannel>& probe,
                                                        const std::string& data);

    bool StartMqttClient(bool report_error = false);
    void ParseServerHello(const cJSON* root);
    bool DecodeHexString(const std::string& hex_string, std::string& decoded);
    bool CryptAesCtr(const uint8_t* input, size_t input_size, const uint8_t* nonce,
                     uint8_t* output);

    bool SendText(const std::string& text) override;
    std::string GetHelloMessage();
};

#endif  // MQTT_PROTOCOL_H
