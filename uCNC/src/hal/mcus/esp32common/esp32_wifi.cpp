/*
	Name: esp32_arduino.cpp
	Description: Contains all Arduino ESP32 C++ to C functions used by µCNC.

	Copyright: Copyright (c) João Martins
	Author: João Martins
	Date: 27-07-2022

	µCNC is free software: you can redistribute it and/or modify
	it under the terms of the GNU General Public License as published by
	the Free Software Foundation, either version 3 of the License, or
	(at your option) any later version. Please see <http://www.gnu.org/licenses/>

	µCNC is distributed WITHOUT ANY WARRANTY;
	Also without the implied warranty of	MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
	See the	GNU General Public License for more details.
*/

#if (defined(ESP32) || defined(ESP32S3) || defined(ESP32C3))
#include <Arduino.h>
#include "esp_task_wdt.h"
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <errno.h>

extern "C"
{
#include "../../../cnc.h"
}

#ifndef BT_ID_MAX_LEN
#define BT_ID_MAX_LEN 32
#endif

#ifndef WIFI_SSID_MAX_LEN
#define WIFI_SSID_MAX_LEN 32
#endif

#ifndef WIFI_HOST
#define WIFI_HOST BOARD_NAME
#endif

#define ARG_MAX_LEN MAX(WIFI_SSID_MAX_LEN, BT_ID_MAX_LEN)

#ifdef ENABLE_WIFI
#include <Update.h>
#include <WiFi.h>
#ifdef ENABLE_mDNS
#include <ESPmDNS.h>
#endif

#ifndef WIFI_USER
#define WIFI_USER "admin"
#endif

#ifndef WIFI_PASS
#define WIFI_PASS "pass"
#endif

#ifndef OTA_PASS
#define OTA_PASS "pass"
#endif

#ifndef OTA_URI
#define OTA_URI "/update"
#endif

typedef struct
{
	uint8_t wifi_on;
	uint8_t wifi_mode;
	uint8_t ssid[WIFI_SSID_MAX_LEN];
	uint8_t pass[WIFI_SSID_MAX_LEN];
	uint8_t host[WIFI_SSID_MAX_LEN];
} wifi_settings_t;

uint16_t wifi_settings_offset;
wifi_settings_t wifi_settings;

/* wifi_settings.wifi_mode values */
#define WIFI_SET_MODE_STA_AP 0
#define WIFI_SET_MODE_STA 1
#define WIFI_SET_MODE_AP 2

static void wifi_settings_restore_defaults(void)
{
	wifi_settings = {0};
#ifdef WIFI_MODE
	wifi_settings.wifi_mode = WIFI_MODE;
#endif
#ifdef WIFI_ON
	wifi_settings.wifi_on = 1;
#endif
	memcpy(wifi_settings.ssid, WIFI_SSID, MIN(strlen(WIFI_SSID), sizeof(wifi_settings.ssid) - 1));
	memcpy(wifi_settings.host, WIFI_HOST, MIN(strlen(WIFI_HOST), sizeof(wifi_settings.host) - 1));
	memcpy(wifi_settings.pass, WIFI_PASS, MIN(strlen(WIFI_PASS), sizeof(wifi_settings.pass) - 1));
	settings_save(wifi_settings_offset, (uint8_t *)&wifi_settings, sizeof(wifi_settings_t));
}

static bool wifi_settings_on_settings_erase(void *args)
{
	if (*((bool *)args))
	{
		wifi_settings_restore_defaults();
	}
	return EVENT_CONTINUE;
}

#if defined(ENABLE_SETTINGS_MODULES) || defined(BOARD_HAS_CUSTOM_SYSTEM_COMMANDS)
CREATE_EVENT_LISTENER(settings_extended_erase, wifi_settings_on_settings_erase);
#endif

/* interval between "Trying to connect to WiFi" messages while not connected */
#ifndef WIFI_CONNECT_STATUS_INTERVAL
#define WIFI_CONNECT_STATUS_INTERVAL 5000
#endif

#include <string.h>
#include <stdbool.h>
#include <errno.h>
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "lwip/sockets.h"
#include "lwip/netdb.h"
#include "lwip/inet.h"

static bool wifi_initialized = false;
static bool wifi_connected = false;
#ifdef ENABLE_mDNS
static bool mdns_started = false;
#endif
static uint32_t wifi_next_info = 0;

#ifdef ENABLE_mDNS
static void esp32_wifi_mdns_start(void)
{
	if (!mdns_started)
	{
		mdns_started = MDNS.begin(WIFI_HOST);
		if (!mdns_started)
		{
			proto_info("mDNS start failed");
		}
		else
		{
			proto_info("mDNS started: %s", WIFI_HOST);
		}
	}
}

static void esp32_wifi_mdns_stop(void)
{
	if (mdns_started)
	{
		MDNS.end();
		mdns_started = false;
	}
}
#endif


extern "C" void esp32_wifi_stop(void)
{
#ifdef ENABLE_mDNS
	esp32_wifi_mdns_stop();
#endif
	if (!wifi_initialized)
		return;

	WiFi.disconnect();
	wifi_initialized = false;
}

extern "C" void esp32_wifi_config(bool force)
{
	/* Always stop and re-init to avoid errors */
	esp32_wifi_stop();
	wifi_connected = false;

	if (force)
	{
		/* bring the WiFi stack up so settings and the static IP can be applied later */
		WiFi.mode(WIFI_AP);
		WiFi.begin();
		WiFi.disconnect();
		return;
	}

	if (wifi_settings.wifi_on == 0)
	{
		WiFi.mode(WIFI_OFF);
		return;
	}

	WiFi.setHostname((const char *)wifi_settings.host);

	if (wifi_settings.wifi_mode == WIFI_SET_MODE_STA)
	{
		WiFi.mode(WIFI_STA);
	}
	else if (wifi_settings.wifi_mode == WIFI_SET_MODE_AP)
	{
		WiFi.mode(WIFI_AP);
	}
	else
	{
		WiFi.mode(WIFI_AP_STA);
	}

	if (wifi_settings.wifi_mode != WIFI_SET_MODE_AP)
	{
#ifdef USE_STATIC_IP
		if (!WiFi.config(IPAddress(STATIC_IP_IP), IPAddress(STATIC_IP_GW), IPAddress(STATIC_IP_SUB)))
		{
			proto_info("Static IP config failed");
		}
#endif
		WiFi.begin((char *)wifi_settings.ssid, (char *)wifi_settings.pass);
		proto_info("Trying to connect to WiFi");
		wifi_next_info = mcu_millis() + WIFI_CONNECT_STATUS_INTERVAL;
	}

	if (wifi_settings.wifi_mode != WIFI_SET_MODE_STA)
	{
		WiFi.softAP(WIFI_SSID, (char *)wifi_settings.pass);
		proto_info("AP started");
		proto_info("SSID>" WIFI_SSID);
		proto_info("AP IP>%s", WiFi.softAPIP().toString().c_str());
		if (wifi_settings.wifi_mode == WIFI_SET_MODE_AP)
		{
#ifdef ENABLE_mDNS
			esp32_wifi_mdns_start();
#endif
		}
	}

	wifi_initialized = true;
}

/* periodically reports the station connection state (STA/STA+AP modes) */
static void esp32_wifi_net_status(void)
{
	if (!wifi_settings.wifi_on)
	{
		return;
	}

	/* AP only mode has no station to connect to */
	if (wifi_settings.wifi_mode == WIFI_SET_MODE_AP)
	{
		return;
	}

	if (WiFi.status() != WL_CONNECTED)
	{
		if (wifi_connected)
		{
			wifi_connected = false;
#ifdef ENABLE_mDNS
			esp32_wifi_mdns_stop();
#endif
			proto_info("Disconnected from WiFi");
		}

		if (wifi_next_info <= mcu_millis())
		{
			wifi_next_info = mcu_millis() + WIFI_CONNECT_STATUS_INTERVAL;
			proto_info("Trying to connect to WiFi");
		}
		return;
	}

	if (!wifi_connected)
	{
		wifi_connected = true;
		proto_info("IP>%s", WiFi.localIP().toString().c_str());
		if (wifi_settings.wifi_mode == WIFI_SET_MODE_STA_AP)
		{
			proto_info("AP IP>%s", WiFi.softAPIP().toString().c_str());
		}
	}

#ifdef ENABLE_mDNS
	esp32_wifi_mdns_start();
#endif
}
#endif

/**
 * Custom WiFi+BT commands
 */
#ifdef BOARD_HAS_CUSTOM_SYSTEM_COMMANDS
extern "C"
{
	bool mcu_custom_grbl_cmd(void *args)
	{
		grbl_cmd_args_t *cmd_params = (grbl_cmd_args_t *)args;
		char arg[ARG_MAX_LEN];
		uint8_t has_arg = (cmd_params->next_char == '=');
		memset(arg, 0, sizeof(arg));

#ifdef ENABLE_WIFI
		if (!strncmp((const char *)(cmd_params->cmd), "WIFI", 4))
		{
			if (!strcmp((const char *)&(cmd_params->cmd)[4], "ON"))
			{
				wifi_settings.wifi_on = 1;
				esp32_wifi_config(false);

				settings_save(wifi_settings_offset, (uint8_t *)&wifi_settings, sizeof(wifi_settings_t));
				*(cmd_params->error) = STATUS_OK;
				return EVENT_HANDLED;
			}

			if (!strcmp((const char *)&(cmd_params->cmd)[4], "OFF"))
			{
				wifi_settings.wifi_on = 0;
				esp32_wifi_config(false);
				settings_save(wifi_settings_offset, (uint8_t *)&wifi_settings, sizeof(wifi_settings_t));
				*(cmd_params->error) = STATUS_OK;
				return EVENT_HANDLED;
			}

			if (!strcmp((const char *)&(cmd_params->cmd)[4], "SSID"))
			{
				if (has_arg)
				{
					int8_t len = parser_get_grbl_cmd_arg(arg, ARG_MAX_LEN);

					if (len < 0)
					{
						*(cmd_params->error) = STATUS_INVALID_STATEMENT;
						return EVENT_HANDLED;
					}

					if (len > WIFI_SSID_MAX_LEN)
					{
						proto_info("WiFi SSID is too long");
					}
					memset(wifi_settings.ssid, 0, sizeof(wifi_settings.ssid));
					strcpy((char *)wifi_settings.ssid, (const char *)arg);
					settings_save(wifi_settings_offset, (uint8_t *)&wifi_settings, sizeof(wifi_settings_t));
					proto_info("WiFi SSID modified");
				}
				else
				{
					proto_info("SSID>%s", wifi_settings.ssid);
				}
				*(cmd_params->error) = STATUS_OK;
				return EVENT_HANDLED;
			}

			if (!strcmp((const char *)&(cmd_params->cmd)[4], "SCAN"))
			{
				proto_info("Scanning Networks");
				int numSsid = WiFi.scanNetworks();
				if (numSsid == -1)
				{
					proto_info("Failed to scan!");
					return EVENT_HANDLED;
				}

				// print the list of networks seen:
				proto_info("%d available networks", numSsid);

				// print the network number and name for each network found:
				for (int netid = 0; netid < numSsid; netid++)
				{
					proto_info("%d) %s\tSignal:  %ddBm", netid, WiFi.SSID(netid).c_str(), WiFi.RSSI(netid));
				}
				*(cmd_params->error) = STATUS_OK;
				return EVENT_HANDLED;
			}

			if (!strcmp((const char *)&(cmd_params->cmd)[4], "SAVE"))
			{
				settings_save(wifi_settings_offset, (uint8_t *)&wifi_settings, sizeof(wifi_settings_t));
				proto_info("WiFi settings saved");
				*(cmd_params->error) = STATUS_OK;
				return EVENT_HANDLED;
			}

			if (!strcmp((const char *)&(cmd_params->cmd)[4], "RESET"))
			{
				wifi_settings_restore_defaults();
				proto_info("WiFi settings restored to defaults");
				*(cmd_params->error) = STATUS_OK;
				return EVENT_HANDLED;
			}

			if (!strcmp((const char *)&(cmd_params->cmd)[4], "MODE"))
			{
				if (has_arg)
				{
					int8_t len = parser_get_grbl_cmd_arg(arg, ARG_MAX_LEN);

					if (len < 0)
					{
						*(cmd_params->error) = STATUS_INVALID_STATEMENT;
						return EVENT_HANDLED;
					}

					int mode = atoi((const char *)arg) - 1;
					if (mode >= 0)
					{
						wifi_settings.wifi_mode = mode;
					}
					else
					{
						proto_info("Invalid value. STA+AP(1), STA(2), AP(3)");
					}
				}

				switch (wifi_settings.wifi_mode)
				{
				case 0:
					proto_info("WiFi mode>STA+AP");
					break;
				case 1:
					proto_info("WiFi mode>STA");
					break;
				case 2:
					proto_info("WiFi mode>AP");
					break;
				}
				*(cmd_params->error) = STATUS_OK;
				return EVENT_HANDLED;
			}

			if (!strcmp((const char *)&(cmd_params->cmd)[4], "PASS") && has_arg)
			{
				int8_t len = parser_get_grbl_cmd_arg(arg, ARG_MAX_LEN);

				if (len < 0)
				{
					*(cmd_params->error) = STATUS_INVALID_STATEMENT;
					return EVENT_HANDLED;
				}
				if (len > WIFI_SSID_MAX_LEN)
				{
					proto_info("WiFi pass is too long");
				}
				memset(wifi_settings.pass, 0, sizeof(wifi_settings.pass));
				strcpy((char *)wifi_settings.pass, (const char *)arg);
				proto_info("WiFi password modified");
				*(cmd_params->error) = STATUS_OK;
				return EVENT_HANDLED;
			}

			if (!strcmp((const char *)&(cmd_params->cmd)[4], "IP"))
			{
				if (wifi_settings.wifi_on)
				{
					switch (wifi_settings.wifi_mode)
					{
					case WIFI_SET_MODE_STA:
						proto_info("IP>%s", WiFi.localIP().toString().c_str());
						break;
					case WIFI_SET_MODE_AP:
						proto_info("AP IP>%s", WiFi.softAPIP().toString().c_str());
						break;
					default:
						proto_info("IP>%s", WiFi.localIP().toString().c_str());
						proto_info("AP IP>%s", WiFi.softAPIP().toString().c_str());
						break;
					}
				}
				else
				{
					proto_info("WiFi is off");
				}

				*(cmd_params->error) = STATUS_OK;
				return EVENT_HANDLED;
			}
		}
#endif
		return EVENT_CONTINUE;
	}

	CREATE_EVENT_LISTENER(grbl_cmd, mcu_custom_grbl_cmd);
}
#endif

/**
 * Flash File System
 */
#define MCU_FLASH_FS_LITTLE_FS 1
#define MCU_FLASH_FS_SPIFFS 2

#ifndef MCU_FLASH_FS
#define MCU_FLASH_FS MCU_FLASH_FS_LITTLE_FS
#endif

#if (MCU_FLASH_FS == MCU_FLASH_FS_LITTLE_FS)
#include "FS.h"
#include <LittleFS.h>
#define FLASH_FS LittleFS
#elif (MCU_FLASH_FS == MCU_FLASH_FS_SPIFFS)
#include "FS.h"
#include <SPIFFS.h>
#define FLASH_FS SPIFFS
#endif

extern "C"
{
/**
 * Implements the function calls for the file system C wrapper
 */
#include "../../../modules/file_system.h"
#define fileptr_t(ptr) static_cast<File>(*(reinterpret_cast<File *>(ptr)))
	fs_t flash_fs;

	int flash_fs_available(fs_file_t *fp)
	{
		return fileptr_t(fp->file_ptr).available();
	}

	void flash_fs_close(fs_file_t *fp)
	{
		fileptr_t(fp->file_ptr).close();
	}

	bool flash_fs_remove(const char *path)
	{
		return FLASH_FS.remove(path);
	}

	bool flash_fs_next_file(fs_file_t *fp, fs_file_info_t *finfo)
	{
		File f = ((File *)fp->file_ptr)->openNextFile();
		if (!f || !finfo)
		{
			return false;
		}
		memset(finfo->full_name, 0, sizeof(finfo->full_name));
		strncpy(finfo->full_name, f.name(), (FS_PATH_NAME_MAX_LEN - strlen(f.name())));
		finfo->is_dir = f.isDirectory();
		finfo->size = f.size();
		finfo->timestamp = f.getLastWrite();
		f.close();
		return true;
	}

	size_t flash_fs_read(fs_file_t *fp, uint8_t *buffer, size_t len)
	{
		size_t min = fileptr_t(fp->file_ptr).available();
		len = MIN(len, min);
		if (min != 0)
			fileptr_t(fp->file_ptr).read(buffer, len);
		return len;
	}

	size_t flash_fs_write(fs_file_t *fp, const uint8_t *buffer, size_t len)
	{
		return fileptr_t(fp->file_ptr).write(buffer, len);
	}

	bool flash_fs_info(const char *path, fs_file_info_t *finfo)
	{
		File f = FLASH_FS.open(path, "r");
		if (f && finfo)
		{
			memset(finfo->full_name, 0, sizeof(finfo->full_name));
			strncpy(finfo->full_name, f.name(), (FS_PATH_NAME_MAX_LEN - strlen(f.name())));
			finfo->is_dir = f.isDirectory();
			finfo->size = f.size();
			finfo->timestamp = (uint32_t)f.getLastWrite();
			f.close();
			return true;
		}

		return false;
	}

	fs_file_t *flash_fs_open(const char *path, const char *mode)
	{
		fs_file_t *fp = (fs_file_t *)calloc(1, sizeof(fs_file_t));
		if (fp)
		{
			fp->file_ptr = calloc(1, sizeof(File));
			if (fp->file_ptr)
			{
				*(static_cast<File *>(fp->file_ptr)) = FLASH_FS.open(path, mode);
				if (*(static_cast<File *>(fp->file_ptr)))
				{
					memset(fp->file_info.full_name, 0, sizeof(fp->file_info.full_name));
					fp->file_info.full_name[0] = '/';
					fp->file_info.full_name[1] = flash_fs.drive;
					fp->file_info.full_name[2] = '/';
					strncat(fp->file_info.full_name, ((File *)fp->file_ptr)->name(), FS_PATH_NAME_MAX_LEN - 3);
					fp->file_info.is_dir = ((File *)fp->file_ptr)->isDirectory();
					fp->file_info.size = ((File *)fp->file_ptr)->size();
					fp->file_info.timestamp = (uint32_t)((File *)fp->file_ptr)->getLastWrite();
					fp->fs_ptr = &flash_fs;
					return fp;
				}
				fs_safe_free(fp->file_ptr);
			}
			fs_safe_free(fp);
		}
		return NULL;
	}

	fs_file_t *flash_fs_opendir(const char *path)
	{
		return flash_fs_open(path, "r");
	}

	bool flash_fs_seek(fs_file_t *fp, uint32_t position)
	{
		return fp->fs_ptr->seek(fp, position);
	}

	bool flash_fs_mkdir(const char *path)
	{
		return FLASH_FS.mkdir(path);
	}

	bool flash_fs_rmdir(const char *path)
	{
		return FLASH_FS.rmdir(path);
	}
}

/**
 * OTA
 */
#ifdef MCU_HAS_FLASHUPDATE
extern "C"
{
#include "../../../modules/flash_update.h"

	size_t esp32_get_flash_size(void)
	{
		return (size_t)((ESP.getFreeSketchSpace() - 0x1000) & 0xFFFFF000);
	}

	bool esp32_flash_begin(size_t filesize)
	{
#ifdef FLASH_FS
		if (!FLASH_FS.begin())
		{
			return false;
		}
#endif
		bool res = Update.begin(filesize, U_FLASH);
		if (!res)
		{
			Update.printError(Serial);
		}
		return res;
	}

	bool esp32_flash_end(bool flush)
	{
		bool res = Update.end(flush);
		if (!res)
		{
			Update.printError(Serial);
		}
		return res;
	}

	size_t esp32_flash_write(uint8_t *data, size_t len)
	{
		size_t res = Update.write(data, len);
		if (!res)
		{
			Update.printError(Serial);
		}
		return res;
	}

	void esp32_restart(void)
	{
		ESP.restart();
	}

	static flash_udpate_t esp32_flashupdate = {.get_flash_size = esp32_get_flash_size, .flash_begin = esp32_flash_begin, .flash_write = esp32_flash_write, .flash_end = esp32_flash_end, .device_restart = esp32_restart};
}
#endif

/**
 * Custom SOCKETS
 */
#if defined(ENABLE_SOCKETS)

static void mcu_wifi_task(void *arg)
{
	esp32_wifi_config(false);

	for (;;)
	{
		if (wifi_settings.wifi_on)
		{
			socket_server_dotasks();
			esp32_wifi_net_status();
		}
		vTaskDelay(1);
	}
}

extern "C"
{
	void esp32_pre_init(void)
	{
#ifdef ENABLE_WIFI
		static bool wifi_boot_init = false;

		/* the bring-up may be called more than once, run it only on the initial boot */
		if (wifi_boot_init)
		{
			return;
		}
		wifi_boot_init = true;

		ESP_ERROR_CHECK(esp_event_loop_create_default());

		esp32_wifi_config(true);
		// register the shared (lwip) socket device as the device default network device
		extern socket_device_t wifi_socket;
		socket_register_device(&wifi_socket);
#endif
	}

	void mcu_wifi_init(void)
	{
		if (FLASH_FS.begin())
		{
			flash_fs = {
				.drive = 'C',
				.open = flash_fs_open,
				.read = flash_fs_read,
				.write = flash_fs_write,
				.seek = flash_fs_seek,
				.available = flash_fs_available,
				.close = flash_fs_close,
				.remove = flash_fs_remove,
				.opendir = flash_fs_opendir,
				.mkdir = flash_fs_mkdir,
				.rmdir = flash_fs_rmdir,
				.next_file = flash_fs_next_file,
				.finfo = flash_fs_info,
				.next = NULL};
			fs_mount(&flash_fs);
		}

#ifdef MCU_HAS_FLASHUPDATE
		flash_update_register(&esp32_flashupdate);
#endif

#ifdef ENABLE_WIFI
		wifi_settings_offset = settings_register_external_setting(sizeof(wifi_settings_t));
		if (settings_load(wifi_settings_offset, (uint8_t *)&wifi_settings, sizeof(wifi_settings_t)))
		{
			wifi_settings_restore_defaults();
		}

#if defined(ENABLE_SETTINGS_MODULES) || defined(BOARD_HAS_CUSTOM_SYSTEM_COMMANDS)
		ADD_EVENT_LISTENER(settings_extended_erase, wifi_settings_on_settings_erase);
#endif

		xTaskCreatePinnedToCore(mcu_wifi_task, "wifiTask", 8192, NULL, 1, NULL, 0);
#endif

#ifdef BOARD_HAS_CUSTOM_SYSTEM_COMMANDS
		ADD_EVENT_LISTENER(grbl_cmd, mcu_custom_grbl_cmd);
#endif
	}
}

#endif

#endif /* defined(ESP32) || defined(ESP32S3) || defined(ESP32C3) */
