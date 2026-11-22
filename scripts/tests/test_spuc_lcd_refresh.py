"""Actual LVGL rendering and production board subclass, simulated SPI/DMA; no device."""
from pathlib import Path
import json,os,shutil,subprocess,tempfile,unittest
ROOT=Path(__file__).resolve().parents[2]
BOARD=ROOT/'main/boards/custom/spuc-s3-n16r8-dualmic-st7789'
@unittest.skipUnless(shutil.which('c++') and shutil.which('cmake') and shutil.which('ninja'),'requires C++/CMake/Ninja')
class RefreshLifecycleTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temporary=None
        if os.environ.get('SPUC_LVGL_HOST_BUILD'):
            cls.base=Path(os.environ['SPUC_LVGL_HOST_BUILD']);cls.base.mkdir(parents=True,exist_ok=True)
        else:
            cls.temporary=tempfile.TemporaryDirectory();cls.base=Path(cls.temporary.name)
        p=cls.base
        conf='#ifndef LV_CONF_H\n#define LV_CONF_H\n#define LV_COLOR_DEPTH 16\n#define LV_MEM_SIZE (256U*1024U)\n#define LV_USE_OS LV_OS_NONE\n#define LV_USE_LOG 0\n#define LV_USE_THORVG_INTERNAL 0\n#endif\n'
        if not (p/'lv_conf.h').exists() or (p/'lv_conf.h').read_text()!=conf:(p/'lv_conf.h').write_text(conf)
        cmake=f'''cmake_minimum_required(VERSION 3.20)
project(spuc_refresh_host C CXX)
set(CONFIG_LV_BUILD_DEMOS OFF CACHE BOOL "" FORCE)
set(CONFIG_LV_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(CONFIG_LV_USE_THORVG_INTERNAL OFF CACHE BOOL "" FORCE)
set(LV_BUILD_CONF_PATH "${{CMAKE_CURRENT_SOURCE_DIR}}/lv_conf.h" CACHE STRING "" FORCE)
add_compile_options(-fsanitize=undefined -fno-sanitize-recover=undefined)
add_link_options(-fsanitize=undefined -fno-sanitize-recover=undefined)
add_subdirectory("{ROOT/'managed_components/lvgl__lvgl'}" lvgl)
add_executable(refresh "{ROOT/'scripts/tests/fixtures/spuc_lcd_refresh_driver.cc'}")
target_compile_features(refresh PRIVATE cxx_std_23)
target_compile_options(refresh PRIVATE -Wall -Wextra -Werror)
target_include_directories(refresh PRIVATE "{ROOT/'scripts/tests/fixtures/lcd_refresh_stubs'}" "{BOARD}")
target_link_libraries(refresh PRIVATE lvgl pthread m)
target_link_options(refresh PRIVATE -Wl,--wrap=lv_display_flush_ready -Wl,--wrap=lv_display_set_flush_cb -Wl,--wrap=lv_draw_sw_rgb565_swap)
'''
        if not (p/'CMakeLists.txt').exists() or (p/'CMakeLists.txt').read_text()!=cmake:(p/'CMakeLists.txt').write_text(cmake)
        with (p/'build.log').open('w') as log:
            subprocess.run(['cmake','-G','Ninja','-S',str(p),'-B',str(p/'build'),'-DCMAKE_C_COMPILER='+shutil.which('cc'),'-DCMAKE_CXX_COMPILER='+shutil.which('c++'),'-DCMAKE_ASM_COMPILER='+shutil.which('cc')],stdout=log,stderr=subprocess.STDOUT,check=True)
            subprocess.run(['cmake','--build',str(p/'build'),'-j','4'],stdout=log,stderr=subprocess.STDOUT,check=True)
        cls.binary=p/'build/refresh'
    @classmethod
    def tearDownClass(cls):
        if cls.temporary:cls.temporary.cleanup()
    def run_case(self,name):
        p=subprocess.run([str(self.binary),name],text=True,capture_output=True,timeout=20)
        self.assertEqual(p.returncode,0,p.stdout+p.stderr)
    def test_pixels_suppressed_and_each_flush_completed_once(self):self.run_case('off')
    def test_normal_dma_keeps_buffer_owned_until_completion(self):self.run_case('normal')
    def test_pending_real_transfer_drained_before_installing_suppression(self):self.run_case('pending')
    def test_interface_transitions_keep_rendering_without_deadlock_or_buffer_change(self):self.run_case('transitions')
    def test_failed_drain_does_not_install_new_callback(self):self.run_case('fail-drain')
    def test_failed_ui_lock_does_not_install_new_callback(self):self.run_case('fail-lock')

class IsolationTests(unittest.TestCase):
    def test_profile_is_b_plus_only_lcd_suppression(self):
        builds=json.loads((BOARD/'config.json').read_text())['builds']
        def cfg(suffix):return dict(x.split('=',1) for x in next(b for b in builds if b['name'].endswith(suffix))['sdkconfig_append'])
        b,i=cfg('-2e-b-trace'),cfg('-2i-lcd-off')
        self.assertEqual({k:v for k,v in i.items() if k not in {'CONFIG_SPUC_LCD_SUPPRESS_REFRESH','CONFIG_SPUC_SCHED_DIAGNOSTICS','CONFIG_SPUC_OPUS_AFFINITY_PROBE'}},b)
        self.assertEqual(i['CONFIG_SPUC_LCD_SUPPRESS_REFRESH'],'y')
        for flag in ['CONFIG_SPUC_SCHED_DIAGNOSTICS','CONFIG_SPUC_OPUS_AFFINITY_PROBE','CONFIG_SPUC_AFE_FETCH_GATE']:self.assertEqual(i[flag],'n')
        self.assertEqual(i['CONFIG_SPUC_TX_TRACE'],'y')
    def test_normal_common_display_and_vendor_port_are_not_replaced(self):
        board=(BOARD/'spuc_s3_board.cc').read_text()
        self.assertIn('#if CONFIG_SPUC_LCD_SUPPRESS_REFRESH',board)
        self.assertIn('new SpiLcdDisplay(',board)
        helper=(BOARD/'lcd_refresh_suppression.h').read_text()
        self.assertLess(helper.index('DisplayLockGuard lock'),helper.index('esp_lcd_panel_io_tx_param'))
        self.assertLess(helper.index('esp_lcd_panel_io_tx_param'),helper.index('lv_display_set_flush_cb'))
