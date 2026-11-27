"""Exercise the production codec against deterministic I2S/clock shims, without a device."""

import importlib.util
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
BOARD = ROOT / "main/boards/custom/spuc-s3-n16r8-dualmic-st7789"


class SpucBoardSelectionTests(unittest.TestCase):
    def test_unique_identity_and_aec_option(self):
        spec = importlib.util.spec_from_file_location("spuc_build", ROOT / "scripts/build.py")
        build = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(build)
        variants = build._collect_variants(idf_version=(6, 0, 3))
        matches = [v for v in variants if v["board"] == "custom/spuc-s3-n16r8-dualmic-st7789"]
        self.assertEqual({v["name"] for v in matches}, {
            "spuc-s3-n16r8-dualmic-st7789", "spuc-s3-n16r8-dualmic-st7789-lcd-diagnostic", "spuc-s3-n16r8-dualmic-st7789-latency", "spuc-s3-n16r8-dualmic-st7789-lcd-mode3-1mhz", "spuc-s3-n16r8-dualmic-st7789-row-diagnostic", "spuc-s3-n16r8-dualmic-st7789-2d", "spuc-s3-n16r8-dualmic-st7789-2e-a-fetchgate", "spuc-s3-n16r8-dualmic-st7789-2e-b-trace", "spuc-s3-n16r8-dualmic-st7789-2f-scheduling", "spuc-s3-n16r8-dualmic-st7789-go-affinity", "spuc-s3-n16r8-dualmic-st7789-2i-lcd-off", "spuc-s3-n16r8-dualmic-st7789-wifi-boot", "spuc-s3-n16r8-dualmic-st7789-wifi-boot-2j1", "spuc-s3-n16r8-dualmic-st7789-2k-fetch-credits", "spuc-s3-n16r8-dualmic-st7789-2k2-diag", "spuc-s3-n16r8-dualmic-st7789-2k3-lvgl", "spuc-s3-n16r8-dualmic-st7789-2k4-lvgl-ui", "spuc-s3-n16r8-dualmic-st7789-2k5-lvgl-content", "spuc-s3-n16r8-dualmic-st7789-2k6d-diag", "spuc-s3-n16r8-dualmic-st7789-2k6d-sched-diag", "spuc-s3-n16r8-dualmic-st7789-2k6e-opus-obs", "spuc-s3-n16r8-dualmic-st7789-2k6f-opus-core1", "spuc-s3-n16r8-dualmic-st7789-display-rot180-spi40", "spuc-s3-n16r8-dualmic-st7789-expressions-1", "spuc-s3-n16r8-dualmic-st7789-expressions-2", "spuc-s3-n16r8-dualmic-st7789-expressions-2-p4", "spuc-s3-n16r8-dualmic-st7789-expressions-2-p4-bi"})
        variant = next(v for v in matches if v["name"] == "spuc-s3-n16r8-dualmic-st7789")
        import json
        normal = next(x for x in json.loads((BOARD / "config.json").read_text())["builds"] if x["name"] == "spuc-s3-n16r8-dualmic-st7789")
        for setting in ("CONFIG_SPUC_ASYNC_CAPTURE=y", "CONFIG_SPUC_LCD_DIAGNOSTIC=n", "CONFIG_SPUC_ROW_DIAGNOSTIC=n", "CONFIG_SPUC_LATENCY_DIAGNOSTICS=n"):
            self.assertIn(setting, normal["sdkconfig_append"])
        self.assertEqual(variant["target"], "esp32s3")
        self.assertEqual(variant["type"], "spuc-s3-n16r8-dualmic-st7789")
        self.assertEqual(variant["config"], "CONFIG_BOARD_TYPE_SPUC_S3_N16R8_DUALMIC_ST7789")
        options = {x["key"]: x for x in variant["build_options"]}
        self.assertEqual(options["aec_mode"]["default"], "device")
        self.assertEqual((BOARD / "spuc_s3_board.cc").read_text().count("DECLARE_BOARD("), 1)


STUBS = {
    "application.h": '#pragma once\n#include "audio/input_metadata.h"\nstruct FakeService {AudioIngressDiagnostics GetInputDiagnostics(){return {};}};\nstruct Application{static Application& GetInstance(){static Application a;return a;} FakeService GetAudioService(){return {};}};\n',
    "freertos/timers.h": """#pragma once
#include "freertos/semphr.h"
constexpr int pdPASS=1,portMAX_DELAY=-1;
struct StaticTimer_t { void* context; };
using TimerHandle_t=StaticTimer_t*;
inline TimerHandle_t xTimerCreateStatic(const char*,int,int,void* ctx,void(*)(TimerHandle_t),StaticTimer_t* storage){storage->context=ctx;return storage;}
inline int xTimerStart(TimerHandle_t,int){return pdPASS;}
inline int xTimerDelete(TimerHandle_t,int){return pdPASS;}
inline void* pvTimerGetTimerID(TimerHandle_t timer){return timer->context;}
""",
    "freertos/semphr.h": """#pragma once
#include <cstdint>
using BaseType_t=int;
using TickType_t=uint32_t;
constexpr int pdFALSE=0,pdTRUE=1;
#define pdMS_TO_TICKS(x) ((x)/10)
struct StaticSemaphore_t { bool ready=false; };
using SemaphoreHandle_t=StaticSemaphore_t*;
SemaphoreHandle_t xSemaphoreCreateBinaryStatic(StaticSemaphore_t*);
BaseType_t xSemaphoreTake(SemaphoreHandle_t,uint32_t);
BaseType_t xSemaphoreGiveFromISR(SemaphoreHandle_t,BaseType_t*);
void vSemaphoreDelete(SemaphoreHandle_t);
""",
    "driver/gpio.h": """#pragma once
using gpio_num_t=int;
constexpr int GPIO_NUM_0=0,GPIO_NUM_7=7,GPIO_NUM_8=8,GPIO_NUM_9=9,GPIO_NUM_10=10,GPIO_NUM_12=12,
 GPIO_NUM_13=13,GPIO_NUM_14=14,GPIO_NUM_15=15,GPIO_NUM_16=16,GPIO_NUM_17=17,
 GPIO_NUM_18=18,GPIO_NUM_NC=-1;
""",
    "esp_timer.h": "#pragma once\n#include <cstdint>\nint64_t esp_timer_get_time();\n",
    "esp_log.h": """#pragma once
inline void fake_log(const char*,const char*,...) {}
#define ESP_LOGI(...) fake_log(__VA_ARGS__)
""",
    "audio_codec.h": r"""#pragma once
#include "audio/input_metadata.h"
#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>
using esp_err_t=int;
constexpr int ESP_OK=0,ESP_FAIL=-1,ESP_ERR_TIMEOUT=1,ESP_ERR_NO_MEM=2;
#define ESP_ERROR_CHECK(x) do { assert((x)==ESP_OK); } while(0)
using portMUX_TYPE=std::mutex;
#define portMUX_INITIALIZER_UNLOCKED {}
#define portENTER_CRITICAL(x) (x)->lock()
#define portEXIT_CRITICAL(x) (x)->unlock()
#define portENTER_CRITICAL_ISR(x) (x)->lock()
#define portEXIT_CRITICAL_ISR(x) (x)->unlock()
#define XIAOZHI_I2S_PORT(x) (x)
constexpr int I2S_ROLE_MASTER=0,I2S_DATA_BIT_WIDTH_16BIT=16,I2S_DATA_BIT_WIDTH_32BIT=32,
 I2S_SLOT_MODE_STEREO=2,I2S_SLOT_BIT_WIDTH_32BIT=32,I2S_GPIO_UNUSED=-1;
struct i2s_chan_config_t { int id; int role; size_t dma_desc_num=4,dma_frame_num=160;
 bool auto_clear_after_cb=false,auto_clear_before_cb=false; };
#define I2S_CHANNEL_DEFAULT_CONFIG(a,b) (i2s_chan_config_t{a,b})
struct clk_cfg_t { int sample_rate_hz; };
struct slot_cfg_t { int data_bit_width; int slot_mode; int slot_bit_width=32; int ws_width=32; };
#define I2S_STD_CLK_DEFAULT_CONFIG(a) (clk_cfg_t{a})
#define I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(a,b) (slot_cfg_t{a,b})
struct gpio_cfg_t { int mclk,bclk,ws,dout,din; };
struct i2s_std_config_t { clk_cfg_t clk_cfg; slot_cfg_t slot_cfg; gpio_cfg_t gpio_cfg; };
struct FakeChannel;
using i2s_chan_handle_t=FakeChannel*;
struct i2s_event_data_t { void* dma_buf; size_t size; };
using callback_t=bool(*)(i2s_chan_handle_t,i2s_event_data_t*,void*);
struct i2s_event_callbacks_t { callback_t on_recv=nullptr,on_recv_q_ovf=nullptr,
 on_sent=nullptr,on_send_q_ovf=nullptr; };
int i2s_new_channel(const i2s_chan_config_t*,i2s_chan_handle_t*,i2s_chan_handle_t*);
int i2s_channel_init_std_mode(i2s_chan_handle_t,const i2s_std_config_t*);
int i2s_channel_register_event_callback(i2s_chan_handle_t,const i2s_event_callbacks_t*,void*);
int i2s_channel_enable(i2s_chan_handle_t);
int i2s_channel_disable(i2s_chan_handle_t);
int i2s_del_channel(i2s_chan_handle_t);
int i2s_channel_preload_data(i2s_chan_handle_t,const void*,size_t,size_t*);
int i2s_channel_read(i2s_chan_handle_t,void*,size_t,size_t*,uint32_t);
int i2s_channel_write(i2s_chan_handle_t,const void*,size_t,size_t*,uint32_t);
class AudioCodec {
public:
 virtual ~AudioCodec()=default;
 virtual void Start() {}
 virtual AudioInputMetadata GetLastInputMetadata() const {return {};}
 virtual void SetOutputVolume(int v){output_volume_=v;}
 virtual void EnableInput(bool v){input_enabled_=v;}
 virtual void EnableOutput(bool v){output_enabled_=v;}
 virtual void OutputData(std::vector<int16_t>& v){Write(v.data(),v.size());}
 virtual void OutputData(std::vector<int16_t>& v,uint32_t){OutputData(v);}
 virtual void CancelOutput(uint32_t){}
 virtual void FlushOutput(){}
 bool InputData(std::vector<int16_t>& v){return Read(v.data(),v.size())>0;}
 int input_channels()const{return input_channels_;}
 bool input_reference()const{return input_reference_;}
protected:
 virtual int Read(int16_t*,int)=0;
 virtual int Write(const int16_t*,int)=0;
 i2s_chan_handle_t tx_handle_=nullptr,rx_handle_=nullptr;
 int input_sample_rate_=0,output_sample_rate_=0,input_channels_=1,output_channels_=1,output_volume_=70;
 bool input_reference_=false,duplex_=false,input_enabled_=false,output_enabled_=false;
};
""",
}

DRIVER = (ROOT / "scripts/tests/fixtures/spuc_codec_driver.cc").read_text()


@unittest.skipUnless(shutil.which("c++"), "requires a host C++ compiler")
class SpucCodecTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        cls.directory = Path(cls.temp.name)
        for name, text in STUBS.items():
            path = cls.directory / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text)
        source = cls.directory / "driver.cc"
        source.write_text(DRIVER)
        cls.binary = cls.directory / "codec-tests"
        subprocess.run([
            "c++", "-std=c++23", "-Wall", "-Wextra", "-Werror", "-pthread",
            "-fsanitize=undefined", "-fno-sanitize-recover=undefined",
            "-DCONFIG_SPUC_AUDIO_DIAGNOSTICS=1", "-DCONFIG_SPUC_ASYNC_CAPTURE=1",
            "-I", str(cls.directory), "-I", str(ROOT / "main"), "-I", str(BOARD), str(source),
            str(BOARD / "dual_mic_i2s_audio_codec.cc"), "-o", str(cls.binary),
        ], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def test_codec_and_reference(self):
        for case in ("history", "pcm", "mmr", "read_partial", "read_timeout", "read_recover", "read_tick_phase",
                     "geometry", "null_dma", "backlog", "gap", "steady", "disable_race",
                     "partial_failure", "bad_request", "no_reference", "write", "write_partial",
                     "write_error", "write_timeout", "cancel", "cancel_partial", "stale"):
            with self.subTest(case=case):
                subprocess.run([str(self.binary), case], check=True, timeout=10)
