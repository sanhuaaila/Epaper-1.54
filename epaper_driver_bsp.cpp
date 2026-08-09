#include <stdio.h>
#include <string.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "epaper_driver_bsp.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "user_config.h"          

static const char *TAG = "driver";

const uint8_t WF_Full_1IN54[159] =
{											
    0x80,	0x48,	0x40,	0x0,	0x0,	0x0,	0x0,	0x0,	0x0,	0x0,	0x0,	0x0,
    0x40,	0x48,	0x80,	0x0,	0x0,	0x0,	0x0,	0x0,	0x0,	0x0,	0x0,	0x0,
    0x80,	0x48,	0x40,	0x0,	0x0,	0x0,	0x0,	0x0,	0x0,	0x0,	0x0,	0x0,
    0x40,	0x48,	0x80,	0x0,	0x0,	0x0,	0x0,	0x0,	0x0,	0x0,	0x0,	0x0,
    0x0,	0x0,	0x0,	0x0,	0x0,	0x0,	0x0,	0x0,	0x0,	0x0,	0x0,	0x0,
    0xA,	0x0,	0x0,	0x0,	0x0,	0x0,	0x0,					
    0x8,	0x1,	0x0,	0x8,	0x1,	0x0,	0x2,					
    0xA,	0x0,	0x0,	0x0,	0x0,	0x0,	0x0,					
    0x0,	0x0,	0x0,	0x0,	0x0,	0x0,	0x0,					
    0x0,	0x0,	0x0,	0x0,	0x0,	0x0,	0x0,					
    0x0,	0x0,	0x0,	0x0,	0x0,	0x0,	0x0,					
    0x0,	0x0,	0x0,	0x0,	0x0,	0x0,	0x0,					
    0x0,	0x0,	0x0,	0x0,	0x0,	0x0,	0x0,					
    0x0,	0x0,	0x0,	0x0,	0x0,	0x0,	0x0,					
    0x0,	0x0,	0x0,	0x0,	0x0,	0x0,	0x0,					
    0x0,	0x0,	0x0,	0x0,	0x0,	0x0,	0x0,					
    0x0,	0x0,	0x0,	0x0,	0x0,	0x0,	0x0,					
    0x22,	0x22,	0x22,	0x22,	0x22,	0x22,	0x0,	0x0,	0x0,			
    0x22,	0x17,	0x41,	0x0,	0x32,	0x20
};

unsigned char WF_PARTIAL_1IN54_0[159] =
{
    0x0,0x40,0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,
    0x80,0x80,0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,
    0x40,0x40,0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,
    0x0,0x80,0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,
    0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,
    0xF,0x0,0x0,0x0,0x0,0x0,0x0,
    0x1,0x1,0x0,0x0,0x0,0x0,0x0,
    0x0,0x0,0x0,0x0,0x0,0x0,0x0,
    0x0,0x0,0x0,0x0,0x0,0x0,0x0,
    0x0,0x0,0x0,0x0,0x0,0x0,0x0,
    0x0,0x0,0x0,0x0,0x0,0x0,0x0,
    0x0,0x0,0x0,0x0,0x0,0x0,0x0,
    0x0,0x0,0x0,0x0,0x0,0x0,0x0,
    0x0,0x0,0x0,0x0,0x0,0x0,0x0,
    0x0,0x0,0x0,0x0,0x0,0x0,0x0,
    0x0,0x0,0x0,0x0,0x0,0x0,0x0,
    0x0,0x0,0x0,0x0,0x0,0x0,0x0,
    0x22,0x22,0x22,0x22,0x22,0x22,0x0,0x0,0x0,
    0x02,0x17,0x41,0xB0,0x32,0x28,
};

epaper_driver_display::epaper_driver_display(int width, int height,custom_lcd_spi_t _lcd_spi_data) : 
    lcd_spi_data(_lcd_spi_data),
    Width(width),
    Height(height) {

    ESP_LOGI(TAG, "Initialize SPI");
	spi_port_init();
	spi_gpio_init();

    buffer = (uint8_t *)heap_caps_malloc(lcd_spi_data.buffer_len, MALLOC_CAP_SPIRAM);
    if (buffer) {
        bufferInPSRAM = true;
    } else {
        ESP_LOGE(TAG, "PSRAM allocation failed for display buffer (%u bytes), trying DRAM", lcd_spi_data.buffer_len);
        buffer = (uint8_t *)malloc(lcd_spi_data.buffer_len);
        bufferInPSRAM = false;
    }
    if (!buffer) {
        ESP_LOGE(TAG, "FATAL: Cannot allocate display buffer from PSRAM or DRAM");
        bufferAllocated = false;
        return;
    }
    bufferAllocated = true;
}

epaper_driver_display::~epaper_driver_display() {
    if (buffer) {
        if (bufferInPSRAM) heap_caps_free(buffer);
        else               free(buffer);
    }
}

void epaper_driver_display::spi_gpio_init() {
    int rst = lcd_spi_data.rst;
    int cs = lcd_spi_data.cs;
    int dc = lcd_spi_data.dc;
    int busy = lcd_spi_data.busy;

    gpio_config_t gpio_conf = {};
	gpio_conf.intr_type = GPIO_INTR_DISABLE;
	gpio_conf.mode = GPIO_MODE_OUTPUT;
	gpio_conf.pin_bit_mask = (0x1ULL<<rst) | (0x1ULL<<dc) | (0x1ULL<<cs);
	gpio_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
	gpio_conf.pull_up_en = GPIO_PULLUP_ENABLE;
	ESP_ERROR_CHECK_WITHOUT_ABORT(gpio_config(&gpio_conf));

	gpio_conf.mode = GPIO_MODE_INPUT;
	gpio_conf.pin_bit_mask = (0x1ULL<<busy);
	ESP_ERROR_CHECK_WITHOUT_ABORT(gpio_config(&gpio_conf));

    set_rst_1();
}

void epaper_driver_display::spi_port_init() {
    int mosi = lcd_spi_data.mosi;
    int scl = lcd_spi_data.scl;
    int spi_host = lcd_spi_data.spi_host;
    esp_err_t ret;
  	spi_bus_config_t buscfg = {};
  	  	buscfg.miso_io_num = -1;
  	  	buscfg.mosi_io_num = mosi;
  	  	buscfg.sclk_io_num = scl;
  	  	buscfg.quadwp_io_num = -1;
  	  	buscfg.quadhd_io_num = -1;
  	  	buscfg.max_transfer_sz = Width * Height;

  	spi_device_interface_config_t devcfg = {};
  	  	devcfg.spics_io_num = -1;
  	  	devcfg.clock_speed_hz = EPD_SPI_CLOCK_HZ;  
  	  	devcfg.mode = 0;
  	  	devcfg.queue_size = 7;

  	ret = spi_bus_initialize((spi_host_device_t)spi_host, &buscfg, SPI_DMA_CH_AUTO);
  	ESP_ERROR_CHECK(ret);
  	ret = spi_bus_add_device((spi_host_device_t)spi_host, &devcfg, &spi);
  	ESP_ERROR_CHECK(ret);
}

void epaper_driver_display::read_busy() {
    int busy = lcd_spi_data.busy;
    // 超时保护：EPD 硬件故障或 BUSY 引脚断线时避免无限阻塞主循环
    // 正常全屏刷新最长约 1.5s，5s 超时留 3x 余量；超时后放弃等待让主循环继续
    const int timeoutMs = 5000;
    int elapsed = 0;
    while (gpio_get_level((gpio_num_t)busy) == 1) {
        if (elapsed >= timeoutMs) {
            ESP_LOGE(TAG, "read_busy timeout: EPD BUSY stuck HIGH for %dms", elapsed);
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
        elapsed += 5;
    }
}

void epaper_driver_display::SPI_SendByte(uint8_t data) {
    esp_err_t ret;
  	spi_transaction_t t; 
  	memset(&t, 0, sizeof(t));
  	t.length = 8;      
  	t.tx_buffer = &data;
  	ret = spi_device_polling_transmit(spi, &t);
  	if (ret != ESP_OK) {
        ESP_LOGE(TAG, "SPI_SendByte failed: %s", esp_err_to_name(ret));
    }
}

void epaper_driver_display::EPD_SendData(uint8_t data) {
    set_dc_1();
  	set_cs_0();
  	SPI_SendByte(data);
  	set_cs_1();
}

void epaper_driver_display::EPD_SendCommand(uint8_t command) {
    set_dc_0();
  	set_cs_0();
  	SPI_SendByte(command);
  	set_cs_1();
}

void epaper_driver_display::writeBytes(uint8_t *buffer,int len) {
    set_dc_1();
  	set_cs_0();
  	esp_err_t ret;
  	spi_transaction_t t; 
  	memset(&t, 0, sizeof(t));
  	t.length = 8 * len;      
  	t.tx_buffer = buffer;
  	ret = spi_device_polling_transmit(spi, &t);
  	if (ret != ESP_OK) {
        ESP_LOGE(TAG, "writeBytes failed: %s", esp_err_to_name(ret));
    }
  	set_cs_1();
}

void epaper_driver_display::writeBytes(const uint8_t *buffer, int len) {
    set_dc_1();
  	set_cs_0();
  	esp_err_t ret;
  	spi_transaction_t t; 
  	memset(&t, 0, sizeof(t));
  	t.length = 8 * len;      
  	t.tx_buffer = buffer;
  	ret = spi_device_polling_transmit(spi, &t);
  	if (ret != ESP_OK) {
        ESP_LOGE(TAG, "writeBytes (const) failed: %s", esp_err_to_name(ret));
    }
  	set_cs_1();
}

void epaper_driver_display::EPD_SetWindows(uint16_t Xstart, uint16_t Ystart, uint16_t Xend, uint16_t Yend)
{
    EPD_SendCommand(0x44);
    EPD_SendData((Xstart>>3) & 0xFF);
    EPD_SendData((Xend>>3) & 0xFF);
	
    EPD_SendCommand(0x45);
    EPD_SendData(Ystart & 0xFF);
    EPD_SendData((Ystart >> 8) & 0xFF);
    EPD_SendData(Yend & 0xFF);
    EPD_SendData((Yend >> 8) & 0xFF);
}

void epaper_driver_display::EPD_SetCursor(uint16_t Xstart, uint16_t Ystart)
{
    EPD_SendCommand(0x4E);
    EPD_SendData(Xstart & 0xFF);

    EPD_SendCommand(0x4F);
    EPD_SendData(Ystart & 0xFF);
    EPD_SendData((Ystart >> 8) & 0xFF);
}

void epaper_driver_display::EPD_SetLut(const uint8_t *lut) {
	EPD_SendCommand(0x32);
    writeBytes(lut,153);
	read_busy();
	
    EPD_SendCommand(0x3f);
    EPD_SendData(lut[153]);
	
    EPD_SendCommand(0x03);
    EPD_SendData(lut[154]);
	
    EPD_SendCommand(0x04);
    EPD_SendData(lut[155]);
	EPD_SendData(lut[156]);
	EPD_SendData(lut[157]);

	EPD_SendCommand(0x2c);
    EPD_SendData(lut[158]);
}

void epaper_driver_display::EPD_TurnOnDisplay() {
    EPD_SendCommand(0x22);
    EPD_SendData(0xc7);
	EPD_SendCommand(0x20);
    read_busy();
}

void epaper_driver_display::EPD_TurnOnDisplayPart() {
    EPD_SendCommand(0x22);
    EPD_SendData(0xcf);
    EPD_SendCommand(0x20);
    read_busy();
}

void epaper_driver_display::EPD_Init() {
    set_rst_1();
  	vTaskDelay(pdMS_TO_TICKS(50));
  	set_rst_0();
  	vTaskDelay(pdMS_TO_TICKS(20));
  	set_rst_1();
  	vTaskDelay(pdMS_TO_TICKS(50));

    read_busy();
    EPD_SendCommand(0x12);  
    read_busy();

    EPD_SendCommand(0x01);
    EPD_SendData(0xC7);
    EPD_SendData(0x00);
    EPD_SendData(0x01);

    EPD_SendCommand(0x11);
    EPD_SendData(0x01);

	EPD_SetWindows(0, Width-1, Height-1, 0);

    EPD_SendCommand(0x3C);
    EPD_SendData(0x01);

    EPD_SendCommand(0x18);
    EPD_SendData(0x80);

    EPD_SendCommand(0x22);
    EPD_SendData(0XB1);
    EPD_SendCommand(0x20);

    EPD_SetCursor(0, Height-1);
	read_busy();
	
	EPD_SetLut(WF_Full_1IN54);
}

void epaper_driver_display::EPD_Clear() {
    if (!buffer || !bufferAllocated) { ESP_LOGE(TAG, "EPD_Clear: buffer not allocated"); return; }
    int buffer_len = lcd_spi_data.buffer_len;
    memset(buffer,0xff,buffer_len);
}

void epaper_driver_display::EPD_Display() {
    int buffer_len = lcd_spi_data.buffer_len;
    if (!buffer) { ESP_LOGE(TAG, "EPD_Display: buffer not allocated"); return; }
    EPD_SendCommand(0x24);
    writeBytes(buffer,buffer_len);
    EPD_TurnOnDisplay();
}

void epaper_driver_display::EPD_DisplayPartBaseImage() {
    int buffer_len = lcd_spi_data.buffer_len;
    if (!buffer) { ESP_LOGE(TAG, "EPD_DisplayPartBaseImage: buffer not allocated"); return; }
    EPD_SendCommand(0x24);
    writeBytes(buffer,buffer_len);
    EPD_SendCommand(0x26);
    writeBytes(buffer,buffer_len);
    EPD_TurnOnDisplay();
}

void epaper_driver_display::EPD_Init_Partial() {
    set_rst_1();
  	vTaskDelay(pdMS_TO_TICKS(50));
  	set_rst_0();
  	vTaskDelay(pdMS_TO_TICKS(20));
  	set_rst_1();
  	vTaskDelay(pdMS_TO_TICKS(50));

	read_busy();
	
	EPD_SetLut(WF_PARTIAL_1IN54_0);

    EPD_SendCommand(0x37); 
    EPD_SendData(0x00);  
    EPD_SendData(0x00);  
    EPD_SendData(0x00);  
    EPD_SendData(0x00); 
    EPD_SendData(0x00);  	
    EPD_SendData(0x40);  
    EPD_SendData(0x00);  
    EPD_SendData(0x00);   
    EPD_SendData(0x00);  
    EPD_SendData(0x00);
	
    EPD_SendCommand(0x3C);
    EPD_SendData(0x80);
	
	EPD_SendCommand(0x22); 
	EPD_SendData(0xc0); 
	EPD_SendCommand(0x20); 
	read_busy();
}

void epaper_driver_display::EPD_DisplayPart() {
    if (!buffer) { ESP_LOGE(TAG, "EPD_DisplayPart: buffer not allocated"); return; }
    EPD_SendCommand(0x24);
    writeBytes(buffer, lcd_spi_data.buffer_len);
    EPD_TurnOnDisplayPart();
}

/**
 * 同步 Base Image（0x26）与当前 buffer 一致
 * 
 * 局部刷新（0xCF）基于 0x24（显示 RAM）和 0x26（Base Image）的差分驱动像素。
 * 如果 0x26 长期不更新，ePaper 内部过渡过程会闪现旧画面。
 * 调用此方法将当前 buffer 写入 0x26，使 Base Image 与显示内容一致，
 * 下次局部刷新时就不会出现闪现。
 * 
 * 注意：此方法只做 SPI 传输，不做 ePaper 刷新（不触发 busy 等待），
 * 因此比 EPD_DisplayPart() 快得多。
 */
void epaper_driver_display::syncBaseImage() {
    if (!buffer) { ESP_LOGE(TAG, "syncBaseImage: buffer not allocated"); return; }
    EPD_SendCommand(0x26);
    writeBytes(buffer, lcd_spi_data.buffer_len);
}

/**
 * 双次局部刷新 + 同步 Base Image（无闪烁清除残影）
 * 
 * 原理：
 * - 局部刷新（0xCF）无黑白闪烁
 * - 第一次刷新：将像素推到目标状态
 * - 第二次刷新：巩固刷新，把未完全到位的像素再推一把
 * - 同步 0x26（Base Image）确保后续局部刷新对比基准正确
 * 
 * 注意：此方法不切换 LUT，始终使用局部 LUT（WF_PARTIAL_1IN54_0）。
 * 初始化后的所有刷新都应使用此方法或 EPD_DisplayPart()。
 */
void epaper_driver_display::EPD_FullRefreshWithBase(void) {
    if (!buffer) { ESP_LOGE(TAG, "EPD_FullRefreshWithBase: buffer not allocated"); return; }
    
    int buffer_len = lcd_spi_data.buffer_len;
    
    // ① 第一次局部刷新：写 0x24 并局部刷新
    EPD_SendCommand(0x24);
    writeBytes(buffer, buffer_len);
    EPD_TurnOnDisplayPart();
    
    // ② 第二次局部刷新：巩固刷新，减少残影
    EPD_SendCommand(0x24);
    writeBytes(buffer, buffer_len);
    EPD_TurnOnDisplayPart();
    
    // ③ 同步 Base Image：写 0x26 与当前显示一致
    EPD_SendCommand(0x26);
    writeBytes(buffer, buffer_len);
}

void epaper_driver_display::EPD_DrawColorPixel(uint16_t x, uint16_t y,uint8_t color) {
    if (x >= Width || y >= Height)
    {
        ESP_LOGE("EPD", "Out of bounds pixel: (%d,%d)", x, y);
        return; 
    }

    uint16_t index = y * (Width / 8) + (x >> 3);
    uint8_t bit = 7 - (x & 0x07);
    if(color == DRIVER_COLOR_WHITE)
    {
        buffer[index] |= (0x01 << bit);
    }
    else
    {
        buffer[index] &= ~(0x01 << bit);
    }
}