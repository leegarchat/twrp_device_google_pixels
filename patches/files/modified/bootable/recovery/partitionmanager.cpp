/*
	Copyright 2014 to 2021 TeamWin
	This file is part of TWRP/TeamWin Recovery Project.

	Copyright (C) 2018-2026 OrangeFox Recovery Project
	This file is part of the OrangeFox Recovery Project.

	TWRP is free software: you can redistribute it and/or modify
	it under the terms of the GNU General Public License as published by
	the Free Software Foundation, either version 3 of the License, or
	(at your option) any later version.

	TWRP is distributed in the hope that it will be useful,
	but WITHOUT ANY WARRANTY; without even the implied warranty of
	MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
	GNU General Public License for more details.

	You should have received a copy of the GNU General Public License
	along with TWRP.  If not, see <http://www.gnu.org/licenses/>.
*/

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <unistd.h>
#include <map>
#include <vector>
#include <algorithm>
#include <fstream>
#include <sstream>
#include <dirent.h>
#include <time.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <grp.h>
#include <pwd.h>
#include <zlib.h>
#include <iostream>
#include <iomanip>
#include <sys/wait.h>
#include <linux/fs.h>
#include <sys/mount.h>
#include <sys/poll.h>
#include <sys/ioctl.h>
#include <linux/dm-ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <linux/types.h>
#include <linux/netlink.h>
#include <android-base/chrono_utils.h>
#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/properties.h>
#include <android-base/strings.h>
#include <fstab/fstab.h>
#include <fs_avb/fs_avb.h>
#include <fs_mgr.h>
#include <fs_mgr_dm_linear.h>
#include <fs_mgr_overlayfs.h>
#include <fs_mgr/roots.h>
#include <libgsi/libgsi.h>
#include <liblp/liblp.h>
#include <libgsi/libgsi.h>
#include <liblp/builder.h>
#include <libsnapshot/snapshot.h>
#include <private/android_filesystem_config.h> /* for AID_SYSTEM */
#include "bootloader_message/include/bootloader_message/bootloader_message.h"
#include "variables.h"
#include "twcommon.h"
#include "partitions.hpp"
#include "data.hpp"
#include "startupArgs.hpp"
#include "twrp-functions.hpp"
#include "fixContexts.hpp"
#include "exclude.hpp"
#include "set_metadata.h"
#include "tw_atomic.hpp"
#include "gui/gui.hpp"
#include "gui/pages.hpp"
#include "progresstracking.hpp"
#include "twrpDigestDriver.hpp"
#include "twrpRepacker.hpp"
#include "adbbu/libtwadbbu.hpp"
#include "kernel_module_loader.hpp"


#ifdef TW_LOAD_VENDOR_MODULES
#include "kernel_module_loader.hpp"
#endif

#ifdef TW_HAS_MTP
#ifdef TW_HAS_LEGACY_MTP
#include "mtp/legacy/mtp_MtpServer.hpp"
#include "mtp/legacy/twrpMtp.hpp"
#include "mtp/legacy/MtpMessage.hpp"
#else
#include "mtp/ffs/mtp_MtpServer.hpp"
#include "mtp/ffs/twrpMtp.hpp"
#include "mtp/ffs/MtpMessage.hpp"
#endif
#endif

extern "C" {
	#include "cutils/properties.h"
	#include "gui/gui.h"
}

#ifdef TW_INCLUDE_CRYPTO
//#include "crypto/fde/cryptfs.h"
#include "gui/rapidxml.hpp"
#ifdef TW_INCLUDE_FBE
#include "Decrypt.h"
#ifdef TW_INCLUDE_FBE_METADATA_DECRYPT
	#ifdef USE_FSCRYPT
	#include "cryptfs.h"
	#include "fscrypt-common.h"	
	#include "MetadataCrypt.h"
	#endif
#endif
#endif
#endif

#ifdef AB_OTA_UPDATER
	#include <BootControlClient.h>
	using android::hal::BootControlClient;
	using android::hal::CommandResult;
#endif

using android::fs_mgr::DestroyLogicalPartition;
using android::fs_mgr::Fstab;
using android::fs_mgr::FstabEntry;
using android::fs_mgr::MetadataBuilder;

extern bool datamedia;
std::vector<users_struct> Users_List;

std::string additional_fstab = "/etc/additional.fstab";

static bool FscryptMountMetadataEncryptedWithTimeout(
	const std::string& blk_device,
	const std::string& mount_point,
	const std::string& fs_type,
	const std::string& extra_fstab,
	const std::string& zoned_device,
	int timeout_seconds) {
	// Fox (malibu zoned userdata): derive the zoned/user-device topology
	// FRESH from the fstab on every call. libfstab parses it into entry
	// fields (is_zoned/user_devices/device_aliased); the one-shot
	// access() gate may have missed late-enumerating UFS LUNs, so an
	// explicitly resolved zoned_device (FoxResolveZonedDevice) wins and
	// is appended when absent.
	bool is_zoned = false;
	std::vector<std::string> user_devices;
	std::vector<bool> device_aliased;
	if (!extra_fstab.empty()) {
		android::fs_mgr::Fstab fstab;
		if (android::fs_mgr::ReadFstabFromFile(extra_fstab, &fstab)) {
			if (auto entry = android::fs_mgr::GetEntryForMountPoint(&fstab, mount_point)) {
				is_zoned = entry->fs_mgr_flags.is_zoned;
				user_devices = entry->user_devices;
				for (int a : entry->device_aliased) device_aliased.push_back(a != 0);
				while (device_aliased.size() < user_devices.size())
					device_aliased.push_back(false);
			} else {
				LOGINFO("Metadata decrypt: no %s entry in %s\n", mount_point.c_str(), extra_fstab.c_str());
			}
		} else {
			LOGINFO("Metadata decrypt: cannot parse %s\n", extra_fstab.c_str());
		}
	}
	if (!zoned_device.empty()) {
		is_zoned = true;
		bool known = false;
		for (const auto& d : user_devices) if (d == zoned_device) { known = true; break; }
		if (!known) {
			user_devices.push_back(zoned_device);
			device_aliased.push_back(false);
		}
	}
	pid_t pid = fork();
	if (pid < 0) {
		LOGERR("Metadata decrypt: failed to fork helper process, errno=%d\n", errno);
		return false;
	}

	if (pid == 0) {
		bool ok = android::vold::fscrypt_mount_metadata_encrypted(
			blk_device,
			mount_point,
			false,
			false,
			fs_type,
			is_zoned,
			user_devices,
			device_aliased,
			0,
			extra_fstab);
		_exit(ok ? 0 : 1);
	}

	int status = 0;
	if (TWFunc::Wait_For_Child_Timeout(pid, &status, "MetadataDecrypt", timeout_seconds) != 0) {
		LOGERR("Metadata decrypt timed out after %d seconds\n", timeout_seconds);
		return false;
	}

	if (!WIFEXITED(status)) {
		LOGERR("Metadata decrypt: helper exited unexpectedly (status=%d)\n", status);
		return false;
	}

	if (WEXITSTATUS(status) != 0) {
		LOGINFO("Metadata decrypt helper reported failure\n");
		return false;
	}

	return true;
}

TWPartitionManager::TWPartitionManager(void) {
	mtp_was_enabled = false;
	mtp_write_fd = -1;
	uevent_pfd.fd = -1;
	stop_backup.set_value(0);
#ifdef AB_OTA_UPDATER
	char slot_suffix[PROPERTY_VALUE_MAX];
	property_get("ro.boot.slot_suffix", slot_suffix, "error");
	if (strcmp(slot_suffix, "error") == 0)
		property_get("ro.boot.slot", slot_suffix, "error");
	Active_Slot_Display = "";
	// Snapshot the PHYSICAL booted slot before anything can spoof it.
	// bootctl get-current-slot reads the (spoofable) cmdline/props on
	// this stack — after a live switch it reports the spoofed slot
	// (proven live: current flips with no reboot). This file is the
	// only unspoofable record; /tmp dies with reboot, so first write
	// per boot always wins and always means "really booted here".
	{
		struct stat st;
		if (stat("/tmp/fox_booted_slot", &st) != 0) {
			FILE* bf = fopen("/tmp/fox_booted_slot", "w");
			if (bf) {
				if (strcmp(slot_suffix, "_b") == 0 || strcmp(slot_suffix, "b") == 0)
					fputs("B", bf);
				else
					fputs("A", bf);
				fclose(bf);
			}
		}
	}
	if (strcmp(slot_suffix, "_a") == 0 || strcmp(slot_suffix, "a") == 0)
		Set_Active_Slot("A");
	else
		Set_Active_Slot("B");
#endif
}

void TWPartitionManager::Set_Crypto_State() {
	char crypto_state[PROPERTY_VALUE_MAX];
	property_get("ro.crypto.state", crypto_state, "error");
	if (strcmp(crypto_state, "error") == 0)
		property_set("ro.crypto.state", "encrypted");
}

int TWPartitionManager::Set_Crypto_Type(const char* crypto_type) {
	char type_prop[PROPERTY_VALUE_MAX];
	property_get("ro.crypto.type", type_prop, "error");
	if (strcmp(type_prop, "error") == 0)
		property_set("ro.crypto.type", crypto_type);
	// Sleep for a bit so that services can start if needed
	sleep(1);
	return 0;
}

void inline Reset_Prop_From_Partition(std::string prop, std::string def, TWPartition *ven, TWPartition *odm) {
	bool prop_on_odm = false, prop_on_vendor = false;
	string prop_value;
	if (odm) {
		string odm_prop = TWFunc::Partition_Property_Get(prop, PartitionManager, "/odm", "etc/build.prop");
		if (!odm_prop.empty()) {
			prop_on_odm = true;
			if (TWFunc::Property_Override(prop, odm_prop) == NOT_AVAILABLE) {
				LOGERR("Unable to override '%s' due to missing libresetprop\n", prop.c_str());
			} else {
				prop_value = android::base::GetProperty(prop, "");
				LOGINFO("Setting '%s' to '%s' from /odm/etc/build.prop\n", prop.c_str(), prop_value.c_str());
			}
		}
	}
	if (ven) {
		string vendor_prop = TWFunc::Partition_Property_Get(prop, PartitionManager, "/vendor", "build.prop");
		if (!vendor_prop.empty()) {
			prop_on_vendor = true;
			if (TWFunc::Property_Override(prop, vendor_prop) == NOT_AVAILABLE) {
				LOGERR("Unable to override '%s' due to missing libresetprop\n", prop.c_str());
			} else {
				prop_value = android::base::GetProperty(prop, "");
				LOGINFO("Setting '%s' to '%s' from /vendor/build.prop\n", prop.c_str(), prop_value.c_str());
			}
		}
	}
	if (!prop_on_odm && !prop_on_vendor && !def.empty()) {
		if (TWFunc::Property_Override(prop, def) == NOT_AVAILABLE) {
			LOGERR("Unable to override '%s' due to missing libresetprop\n", prop.c_str());
		} else {
			prop_value = android::base::GetProperty(prop, "");
			LOGINFO("Setting '%s' to default value (%s)\n", prop.c_str(), prop_value.c_str());
		}
	}
	prop_value = android::base::GetProperty(prop, "");
	if (!prop_on_odm && !prop_on_vendor && !prop_value.empty() && def.empty()) {
		if(TWFunc::Delete_Property(prop) == NOT_AVAILABLE) {
			LOGERR("Unable to delete '%s' due to missing libresetprop\n", prop.c_str());
		} else {
			LOGINFO("Deleting property '%s'\n", prop.c_str());
		}
	}
}

void inline Process_ResetProps(TWPartition *ven, TWPartition *odm) {
	// Reset the crypto volume props according to os.
	Reset_Prop_From_Partition("ro.crypto.dm_default_key.options_format.version", "", ven, odm);
	Reset_Prop_From_Partition("ro.crypto.volume.metadata.method", "", ven, odm);
	Reset_Prop_From_Partition("ro.crypto.volume.options", "", ven, odm);
#ifdef OF_FORCE_CASEFOLDING
	LOGINFO("Force setting casefolding props to true\n");
	TWFunc::Property_Override("external_storage.casefold.enabled", "1");
	TWFunc::Property_Override("external_storage.sdcardfs.enabled", "0");
#else
	Reset_Prop_From_Partition("external_storage.casefold.enabled", "", ven, odm);
	Reset_Prop_From_Partition("external_storage.sdcardfs.enabled", "", ven, odm);
#endif
}

static inline std::string KM_Ver_From_Manifest(std::string ver) {
	TWFunc::Get_Service_From_Manifest("/vendor", "android.hardware.keymaster", ver);
	#ifdef OF_NO_KEYMASTER_VER_4X
	LOGINFO("Keymaster_Ver::OF_NO_KEYMASTER_VER_4X is enabled; keymaster_ver will be set to '%s'\n", ver.c_str());
	#else
	if (strstr(ver.c_str(), "4")) {
		ver = "4.x";
	}
	#endif
	return ver;
}
void inline Process_Keymaster_Version(TWPartition *ven, bool Display_Error) {

	LOGINFO("Keymaster_Ver::KeyMint Start custom code'\n");

	std::string product_device = android::base::GetProperty("ro.product.device", "");
    if (ven) ven->UnMount(Display_Error);
    LOGINFO("Keymaster_Ver::Tensor device detected (%s); forcing empty keymaster_ver to use AIDL KeyMint path\n", product_device.c_str());
    android::base::SetProperty(TW_KEYMASTER_VERSION_PROP, "");
    return;


	std::string keymint_version;
	TWFunc::Get_Service_From_Manifest("/vendor", "android.hardware.security.keymint", keymint_version);
	if (keymint_version.empty()) {
		TWFunc::Get_Service_From_Manifest("", "android.hardware.security.keymint", keymint_version);
	}
	LOGINFO("Keymaster_Ver::KeyMint manifest probe result='%s'\n", keymint_version.c_str());
	if (!keymint_version.empty()) {
		if (ven) ven->UnMount(Display_Error);
		LOGINFO("Keymaster_Ver::KeyMint AIDL detected in vendor manifest (version '%s'); skipping legacy keymaster_ver override\n", keymint_version.c_str());
		android::base::SetProperty(TW_KEYMASTER_VERSION_PROP, "");
		return;
	}
	LOGINFO("Keymaster_Ver::KeyMint End custom code'\n");
    

	// Fetch the Keymaster Service version to be started
	std::string version;
#ifndef TW_FORCE_KEYMASTER_VER
	version = KM_Ver_From_Manifest(version);

	/* If we are unable to get the version from device vendor then
		* set the version from the keymaster_ver prop if set
		*/
	if (version.empty()) {
		// unmount partition(s)
		if (ven) ven->UnMount(Display_Error);

		// Use keymaster_ver prop set from device tree (if exists)
		version = android::base::GetProperty(TW_KEYMASTER_VERSION_PROP, version);
		if (version.empty()) {
			LOGINFO("Keymaster_Ver::Unable to find vendor manifest on the device, and no default value set. Checking the ramdisk manifest\n");
			version = KM_Ver_From_Manifest(version);
		} else {
			LOGINFO("Keymaster_Ver::Unable to find vendor manifest on the device. Setting to default value.\n");
		}
	} else {
		if (ven) ven->UnMount(Display_Error);
	}
#else
	if (ven) ven->UnMount(Display_Error);

	version = android::base::GetProperty(TW_KEYMASTER_VERSION_PROP, version);
	if (version.empty()) {
		LOGINFO("Keymaster_Ver::Force Keymaster_Ver flag found, but keymaster_ver prop not set.\n");
	} else {
		LOGINFO("Keymaster_Ver::Force Keymaster_Ver flag found.\n");
	}
#endif
	if (version.empty()) // defective device tree - apply a default
		version = "4.x";

	LOGINFO("Keymaster_Ver::Using keymaster version '%s' for decryption\n", version.c_str());
	android::base::SetProperty(TW_KEYMASTER_VERSION_PROP, version.c_str());
}


#define AVB_MAGIC "AVB0"
#define AVB_MAGIC_LEN 4
#define AVB_VBMETA_FLAGS_OFFSET 123

// disable AVB2.0 in vbmeta/vbmeta_system
bool Do_Disable_AVB2(string File_Name, char Disable_Flags, bool Display_Info) {
	char AVB_MAGIC_BUF[AVB_MAGIC_LEN + 1] = {0}, flags_buf[1] = {0};
	int _ret;
	bool ret = false;
	string dev = "/dev/block/bootdevice/by-name/";

	FILE *vbmetaFile = fopen((dev + File_Name).c_str(), "rb+");
	if (vbmetaFile != NULL) {
		fread(&AVB_MAGIC_BUF, AVB_MAGIC_LEN, 1, vbmetaFile);
		if(strncmp(AVB_MAGIC, AVB_MAGIC_BUF, AVB_MAGIC_LEN) != 0) goto exit;
		fseek(vbmetaFile, AVB_VBMETA_FLAGS_OFFSET, SEEK_SET);
		_ret = fread(&flags_buf, 1, 1, vbmetaFile);
		if(!_ret) goto exit;
		if (flags_buf[0] != Disable_Flags) {
			fseek(vbmetaFile, AVB_VBMETA_FLAGS_OFFSET, SEEK_SET);
			_ret = fwrite(&Disable_Flags, 1, 1, vbmetaFile);
			if(!_ret) goto exit;
		}
		ret = true;
	}

exit:
	if (vbmetaFile) {
		fclose(vbmetaFile);
		vbmetaFile = nullptr;
	}
	if (Display_Info) {
		auto msg = ret ? Msg(msg::kHighlight, "disable_avb2_success_msg=Disable vbmeta AVB2.0: processing '{1}' successfully.")(File_Name)
						: Msg(msg::kError, "disable_avb2_fail_msg=Disable vbmeta AVB2.0: processing '{1}' failed!")(File_Name);
		gui_msg(msg);
	}
	return ret;
}

bool TWPartitionManager::Disable_AVB2(bool Display_Info) {
	char disable_flags = AVB_VBMETA_IMAGE_FLAGS_VERIFICATION_DISABLED;
#ifdef AB_OTA_UPDATER
	return Do_Disable_AVB2("vbmeta_a", disable_flags, Display_Info)
			&& Do_Disable_AVB2("vbmeta_system_a", disable_flags, Display_Info)
			&& Do_Disable_AVB2("vbmeta_b", disable_flags, Display_Info)
			&& Do_Disable_AVB2("vbmeta_system_b", disable_flags, Display_Info);
#else
	bool vb = false;
	bool vb_sys = false;
	string dev = "/dev/block/bootdevice/by-name/";

	string part = "vbmeta";
	if (TWFunc::Path_Exists(dev + part)) {
		vb = Do_Disable_AVB2(part, disable_flags, Display_Info);
	}

	part = "vbmeta_system";
	if (TWFunc::Path_Exists(dev + part)) {
		vb_sys = Do_Disable_AVB2(part, disable_flags, Display_Info);
	}

	return (vb && vb_sys);
#endif
}

int TWPartitionManager::Process_Fstab(string Fstab_Filename, bool Display_Error, bool recovery_mode) {
	FILE *fstabFile;
	char fstab_line[MAX_FSTAB_LINE_LENGTH];
	bool parse_userdata = false;
	std::map<string, Flags_Map> twrp_flags;

	fstabFile = fopen("/etc/twrp.flags", "rt");
	if (Get_Super_Status()) {
		Setup_Super_Devices();
	}
	if (fstabFile != NULL) {
		LOGINFO("Reading /etc/twrp.flags\n");
		while (fgets(fstab_line, sizeof(fstab_line), fstabFile) != NULL) {
			size_t line_size = strlen(fstab_line);
			if (fstab_line[line_size - 1] != '\n')
				fstab_line[line_size] = '\n';
			Flags_Map line_flags;
			line_flags.Primary_Block_Device = "";
			line_flags.Alternate_Block_Device = "";
			line_flags.fstab_line = (char*)malloc(MAX_FSTAB_LINE_LENGTH);
			if (!line_flags.fstab_line) {
				LOGERR("malloc error on line_flags.fstab_line\n");
				return false;
			}
			memcpy(line_flags.fstab_line, fstab_line, MAX_FSTAB_LINE_LENGTH);
			bool found_separator = false;
			char *fs_loc = NULL;
			char *block_loc = NULL;
			char *flags_loc = NULL;
			size_t index, item_index = 0;
			for (index = 0; index < line_size; index++) {
				if (fstab_line[index] <= 32) {
					fstab_line[index] = '\0';
					found_separator = true;
				} else if (found_separator) {
					if (item_index == 0) {
						fs_loc = fstab_line + index;
					} else if (item_index == 1) {
						block_loc = fstab_line + index;
					} else if (item_index > 1) {
						char *ptr = fstab_line + index;
						if (*ptr == '/') {
							line_flags.Alternate_Block_Device = ptr;
						} else if (strlen(ptr) > strlen("flags=") && strncmp(ptr, "flags=", strlen("flags=")) == 0) {
							flags_loc = ptr;
							// Once we find the flags=, we're done scanning the line
							break;
						}
					}
					found_separator = false;
					item_index++;
				}
			}
			if (block_loc)
				line_flags.Primary_Block_Device = block_loc;
			if (fs_loc)
				line_flags.File_System = fs_loc;
			if (flags_loc)
				line_flags.Flags = flags_loc;
			string Mount_Point = fstab_line;
			twrp_flags[Mount_Point] = line_flags;
			memset(fstab_line, 0, sizeof(fstab_line));
		}
		fclose(fstabFile);
	}
	TWPartition *data = NULL;
	TWPartition *meta = NULL;
#ifndef TW_SKIP_ADDITIONAL_FSTAB
parse:
#endif
	fstabFile = fopen(Fstab_Filename.c_str(), "rt");
	if (!parse_userdata && fstabFile == NULL) {
		LOGERR("Critical Error: Unable to open fstab at '%s'.\n", Fstab_Filename.c_str());
		return false;
	} else
		LOGINFO("Reading %s\n", Fstab_Filename.c_str());

	while (fgets(fstab_line, sizeof(fstab_line), fstabFile) != NULL) {
		if (strstr(fstab_line, "swap"))
			continue; // Skip swap in recovery

		if (fstab_line[0] == '#')
			continue;

		if (parse_userdata) {
			if (TWFunc::HasDelimitedWord(fstab_line, "/metadata") && !strstr(fstab_line, "/data")) {
				if (meta) {
					Partitions.erase(std::find(Partitions.begin(), Partitions.end(), meta));
					delete meta;
					meta = NULL;
				}
			} else if (TWFunc::HasDelimitedWord(fstab_line, "/data")) {
				if (data) {
					Partitions.erase(std::find(Partitions.begin(), Partitions.end(), data));
					delete data;
					data = NULL;
				}
			} else {
				continue;
			}
		}


		size_t line_size = strlen(fstab_line);
		if (fstab_line[line_size - 1] != '\n')
			fstab_line[line_size] = '\n';

		TWPartition* partition = new TWPartition();
		if (partition->Process_Fstab_Line(fstab_line, Display_Error, parse_userdata ? NULL : &twrp_flags)) {
			if (partition->Mount_Point == "/data") data = partition;
			if (partition->Mount_Point == "/metadata") meta = partition;
			if (partition->Is_Super && !Prepare_Super_Volume(partition)) {
				goto clear;
			}
			Partitions.push_back(partition);
		}
		else
clear:
			delete partition;

		memset(fstab_line, 0, sizeof(fstab_line));
	}
	fclose(fstabFile);

	if (!parse_userdata && twrp_flags.size() > 0) {
		LOGINFO("Processing remaining twrp.flags\n");
		// Add any items from twrp.flags that did not exist in the recovery.fstab
		for (std::map<string, Flags_Map>::iterator mapit=twrp_flags.begin(); mapit!=twrp_flags.end(); mapit++) {
			if (Find_Partition_By_Path(mapit->first) == NULL) {
				TWPartition* partition = new TWPartition();
				if (partition->Process_Fstab_Line(mapit->second.fstab_line, Display_Error, NULL))
					Partitions.push_back(partition);
				else
					delete partition;
			}
			if (mapit->second.fstab_line)
				free(mapit->second.fstab_line);
			mapit->second.fstab_line = NULL;
		}
	}

#ifdef TW_LOAD_VENDOR_MODULES
	KernelModuleLoader::Load_Vendor_Modules();
#endif

	TWPartition* ven = PartitionManager.Find_Partition_By_Path("/vendor");
	TWPartition* odm = PartitionManager.Find_Partition_By_Path("/odm");
	if (recovery_mode && !parse_userdata) {
		if (ven) ven->Mount(Display_Error);
		if (odm) odm->Mount(Display_Error);

		Process_ResetProps(ven, odm);
		parse_userdata = true;

#ifndef TW_SKIP_ADDITIONAL_FSTAB
		// Now Fetch the additional fstab
		if (TWFunc::Find_Fstab(Fstab_Filename)) {
			LOGINFO("Fstab: %s\n", Fstab_Filename.c_str());
			TWFunc::copy_file(Fstab_Filename, additional_fstab, 0600, false);
			Fstab_Filename = additional_fstab;
			property_set("fstab.additional", "1");
			goto parse;
		} else {
			LOGINFO("Unable to parse vendor fstab\n");
		}
	}
	LOGINFO("Done processing fstab files\n");
#else
		LOGINFO("Skipping Additional Fstab Processing\n");
		property_set("fstab.additional", "0");
	}
#endif

	usleep(65536);
	if (odm) odm->UnMount(Display_Error);
	if (recovery_mode)
		Process_Keymaster_Version(ven, false);
	if (ven) ven->UnMount(Display_Error);
#ifdef OF_LOAD_ROM_MODULES
	// Services that start on this property must not see the ROM's /vendor:
	// they would load its libraries and keep it mounted.
	if (!android::base::GetBoolProperty(TW_MODULES_MOUNTED_PROP, false))
		android::base::SetProperty(TW_MODULES_MOUNTED_PROP, "true");
#endif
	// Fox: super-first vector order (mount menu + /etc/fstab follow it)
	// from the very first parse; the rescan fast-paths (nothing missing)
	// and only reorders + rewrites fstab when startup left strays.
	Fox_Rescan_Super_Volumes();
	return true;
}

void TWPartitionManager::Setup_Fstab_Partitions(bool Display_Error) {
		TWPartition* settings_partition = NULL;
		TWPartition* andsec_partition = NULL;
		std::vector<TWPartition*>::iterator iter;
		unsigned int storageid = 1 << 16;	// upper 16 bits are for physical storage device, we pretend to have only one

		for (iter = Partitions.begin(); iter != Partitions.end(); iter++) {
			(*iter)->Partition_Post_Processing(Display_Error);

			if ((*iter)->Is_Storage) {
				++storageid;
				(*iter)->MTP_Storage_ID = storageid;
			}

			if (!settings_partition && (*iter)->Is_Settings_Storage && (*iter)->Is_Present)
				settings_partition = (*iter);
			else
				(*iter)->Is_Settings_Storage = false;

			if (!andsec_partition && (*iter)->Has_Android_Secure && (*iter)->Is_Present)
				andsec_partition = (*iter);
			else
				(*iter)->Has_Android_Secure = false;
		}

		Unlock_Block_Partitions();

		//Setup Apex before decryption
		TWPartition* sys = PartitionManager.Find_Partition_By_Path(PartitionManager.Get_Android_Root_Path());
		TWPartition* ven = PartitionManager.Find_Partition_By_Path("/vendor");
		if (sys) {
			if (sys->Get_Super_Status()) {
				sys->Mount(Display_Error);
				if (ven) {
					ven->Mount(Display_Error);
				}
	#ifdef TW_EXCLUDE_APEX
				LOGINFO("Apex is disabled in this build\n");
	#else
				twrpApex apex;
				if (!apex.loadApexImages()) {
					LOGERR("Unable to load apex images from %s\n", APEX_DIR);
					property_set("twrp.apex.loaded", "false");
				} else {
					property_set("twrp.apex.loaded", "true");
				}
				TWFunc::check_and_run_script("/sbin/resyncapex.sh", "apex");
	#endif
			}
		}
	#ifndef USE_VENDOR_LIBS
		if (ven)
			ven->UnMount(Display_Error);
		if (sys)
			sys->UnMount(Display_Error);
	#endif

		if (!datamedia && !settings_partition && Find_Partition_By_Path("/sdcard") == NULL && Find_Partition_By_Path("/internal_sd") == NULL && Find_Partition_By_Path("/internal_sdcard") == NULL && Find_Partition_By_Path("/emmc") == NULL) {
			// Attempt to automatically identify /data/media emulated storage devices
			TWPartition* Dat = Find_Partition_By_Path("/data");
			if (Dat) {
				LOGINFO("Using automatic handling for /data/media emulated storage device.\n");
				datamedia = true;
				Dat->Setup_Data_Media();
				settings_partition = Dat;
				// Since /data was not considered a storage partition earlier, we still need to assign an MTP ID
				++storageid;
				Dat->MTP_Storage_ID = storageid;
			}
		}
		if (!settings_partition) {
			for (iter = Partitions.begin(); iter != Partitions.end(); iter++) {
				if ((*iter)->Is_Storage) {
					settings_partition = (*iter);
					break;
				}
			}
			if (!settings_partition)
				LOGERR("Unable to locate storage partition for storing settings file.\n");
		}
		if (!Write_Fstab()) {
			if (Display_Error)
				LOGERR("Error creating fstab\n");
			else
				LOGINFO("Error creating fstab\n");
		}

		if (andsec_partition) {
			Setup_Android_Secure_Location(andsec_partition);
		} else if (settings_partition) {
			Setup_Android_Secure_Location(settings_partition);
		}
		if (settings_partition) {
			Setup_Settings_Storage_Partition(settings_partition);
		}

	#ifdef TW_INCLUDE_CRYPTO
		DataManager::SetValue(TW_IS_ENCRYPTED, 1);
		Decrypt_Data();
	#endif

		Update_System_Details();
		if (Get_Super_Status())
			Setup_Super_Partition();
		UnMount_Main_Partitions();
	#ifdef AB_OTA_UPDATER
		DataManager::SetValue("tw_active_slot", Get_Active_Slot_Display());
	#endif
		setup_uevent();
}


int TWPartitionManager::Write_Fstab(void) {
	FILE *fp;
	std::vector<TWPartition*>::iterator iter;
	string Line;

	fp = fopen("/etc/fstab", "w");
	if (fp == NULL) {
		LOGINFO("Can not open /etc/fstab.\n");
		return false;
	}
	for (iter = Partitions.begin(); iter != Partitions.end(); iter++) {
		if ((*iter)->Can_Be_Mounted) {
			Line = (*iter)->Actual_Block_Device + " " + (*iter)->Mount_Point + " " + (*iter)->Current_File_System +
				((*iter)->Mount_Read_Only ? " ro " : " rw ") + "0 0\n";
			fputs(Line.c_str(), fp);
		}
		// Handle subpartition tracking
		if ((*iter)->Is_SubPartition) {
			TWPartition* ParentPartition = Find_Partition_By_Path((*iter)->SubPartition_Of);
			if (ParentPartition)
				ParentPartition->Has_SubPartition = true;
			else
				LOGERR("Unable to locate parent partition '%s' of '%s'\n", (*iter)->SubPartition_Of.c_str(), (*iter)->Mount_Point.c_str());
		}
	}
	fclose(fp);
	return true;
}

// Fox (malibu zoned userdata): resolve the zoned device node FRESH from
// /etc/recovery.fstab on every call, with a bounded wait for late UFS
// enumeration. libfstab bakes an access() existence gate into data_rec
// ONCE at parse time; on units where the zoned LUN enumerates late the
// gate misses and vold permanently reads the base metadata key dir
// instead of <dir>/default/ (field-proven: kodiak resolves, grizzly does
// not, identical binaries). The resolved path rides the existing vold
// zoned_device parameter (empty = stock fallback to the parsed entry,
// i.e. today's behavior).
static std::string FoxResolveZonedDevice(void) {
	std::string fstab_path = "/etc/recovery.fstab";
	std::ifstream fp(fstab_path.c_str());
	if (!fp.is_open()) {
		LOGINFO("FoxResolveZonedDevice: cannot open %s\n", fstab_path.c_str());
		return "";
	}
	std::string line, zoned;
	while (std::getline(fp, line)) {
		if (line.empty() || line[0] == '#')
			continue;
		std::istringstream ss(line);
		std::string blk, mnt;
		if (!(ss >> blk >> mnt) || mnt != "/data")
			continue;
		std::string::size_type p = line.find("device=zoned:");
		if (p == std::string::npos)
			return "";
		p += strlen("device=zoned:");
		std::string::size_type e = line.find_first_of(" \t,", p);
		zoned = line.substr(p, e == std::string::npos ? e : e - p);
		break;
	}
	if (zoned.empty())
		return "";
	struct stat st;
	if (stat(zoned.c_str(), &st) == 0) {
		LOGINFO("FoxResolveZonedDevice: %s present\n", zoned.c_str());
		return zoned;
	}
	// Declared but not enumerated yet (ufs.async_probe): bounded wait.
	// Zero penalty when present (kodiak path); slow units get one wait.
	for (int i = 0; i < 12; i++) {
		sleep(1);
		if (stat(zoned.c_str(), &st) == 0) {
			LOGINFO("FoxResolveZonedDevice: %s appeared after %ds\n", zoned.c_str(), i + 1);
			return zoned;
		}
	}
	LOGINFO("FoxResolveZonedDevice: %s still absent after 12s, leaving empty\n", zoned.c_str());
	return "";
}

void TWPartitionManager::Decrypt_Data() {
	#ifdef TW_INCLUDE_CRYPTO
	TWPartition* Decrypt_Data = Find_Partition_By_Path("/data");
	if (Decrypt_Data && Decrypt_Data->Is_Encrypted && !Decrypt_Data->Is_Decrypted) {
		Set_Crypto_State();
		TWPartition* Key_Directory_Partition = Find_Partition_By_Path(Decrypt_Data->Key_Directory);
		if (Key_Directory_Partition != nullptr)
			if (!Key_Directory_Partition->Is_Mounted())
				Mount_By_Path(Decrypt_Data->Key_Directory, false);
		if (!Decrypt_Data->Key_Directory.empty()) {
			Set_Crypto_Type("file");
			if (Decrypt_Data->Mount_Point == "/data" && !Decrypt_Data->Fstab_File_System.empty() && Decrypt_Data->Current_File_System != Decrypt_Data->Fstab_File_System) {
				LOGINFO("Metadata decrypt: overriding /data fs type from '%s' to fstab '%s'\n", Decrypt_Data->Current_File_System.c_str(), Decrypt_Data->Fstab_File_System.c_str());
				Decrypt_Data->Current_File_System = Decrypt_Data->Fstab_File_System;
			}
#ifdef TW_INCLUDE_FBE_METADATA_DECRYPT
#ifdef USE_FSCRYPT
			std::string keymint_cpp_state = android::base::GetProperty("init.svc.vendor.keymint-trusty", "");
			std::string keymint_rust_state = android::base::GetProperty("init.svc.vendor.keymint.rust-trusty", "");
			bool keymint_state_known = !keymint_cpp_state.empty() || !keymint_rust_state.empty();
			bool keymint_running = keymint_cpp_state == "running" || keymint_rust_state == "running";
			if (keymint_state_known && !keymint_running) {
				LOGINFO("Skipping metadata decrypt: neither KeyMint service is running (cpp='%s', rust='%s')\n",
					keymint_cpp_state.c_str(), keymint_rust_state.c_str());
			} else {
				// Fox (malibu): Trusty/keystore2 can still be settling when
				// the first helper runs — grizzly fails the single attempt
				// while kodiak passes with identical binaries. Retry the
				// helper instead of failing the whole boot decrypt on a
				// transient miss.
				//
				// Fox (malibu zoned userdata): the vold zoned_device param
				// is resolved FRESH here, per attempt, from
				// /etc/recovery.fstab — not from the one-shot libfstab
				// parse whose access() gate bakes UFS enumeration timing
				// into data_rec permanently. On units where the zoned LUN
				// (by-name/zoned_device, sde) enumerates late
				// (ufs.async_probe), the gate misses and vold reads the
				// base metadata key dir instead of <dir>/default/ — while
				// the key was provisioned under default/ (kodiak works,
				// grizzly fails, identical binaries). Bounded wait covers
				// the late-enumeration case; truly absent node = "" =
				// today's behavior (plus the read-path fallback below).
				std::string fox_zoned = FoxResolveZonedDevice();
				bool md_ok = false;
				for (int md_try = 0; md_try < 3 && !md_ok; md_try++) {
					if (md_try > 0) {
						LOGINFO("Metadata decrypt: retry %d/3 after 5s settle\n", md_try + 1);
						sleep(5);
					}
					// meta-fix (pixelrunatboot boot stage) umounts
					// /metadata concurrently; a stolen mount turns this
					// attempt into rootfs garbage (seen in the field).
					// Re-mount is a no-op when already mounted.
					if (!Decrypt_Data->Key_Directory.empty())
						Mount_By_Path("/metadata", false);
					md_ok = FscryptMountMetadataEncryptedWithTimeout(
						Decrypt_Data->Actual_Block_Device,
						Decrypt_Data->Mount_Point,
						Decrypt_Data->Current_File_System,
						TWFunc::Path_Exists(additional_fstab) ? additional_fstab : "",
						fox_zoned,
						120);
				}
				if (md_ok) {
				std::string crypto_blkdev = android::base::GetProperty("ro.crypto.fs_crypto_blkdev", "error");
				Decrypt_Data->Decrypted_Block_Device = crypto_blkdev;
				LOGINFO("Successfully decrypted metadata encrypted data partition with new block device: '%s'\n", crypto_blkdev.c_str());
#endif
				Decrypt_Data->Is_Decrypted = true; // Needed to make the mount function work correctly
				int retry_count = 10;
				while (!Decrypt_Data->Mount(false) && --retry_count)
					usleep(500);
				if (Decrypt_Data->Mount(false)) {
					// Metadata decrypt mounts /data via fs_mgr_do_mount() in a forked
					// child, bypassing TWPartition::Mount() and Check_FS_Type().
					// Current_File_System is still "ext4" (encrypted block unprobed).
					// Re-probe the now-decrypted block device to detect f2fs.
					Decrypt_Data->Check_FS_Type();
					// f2fs checkpoint commit: without explicit commit, f2fs may still
					// have checkpoint disabled (from a prior OTA), causing all recovery
					// writes to be rolled back.
					if (Decrypt_Data->Current_File_System == "f2fs") {
						string cp_opts = Decrypt_Data->Mount_Options;
						size_t cpos = cp_opts.find("checkpoint_merge");
						if (cpos != string::npos) {
							size_t cend = cpos + strlen("checkpoint_merge");
							if (cend < cp_opts.size() && cp_opts[cend] == ',') cend++;
							else if (cpos > 0 && cp_opts[cpos-1] == ',') cpos--;
							cp_opts.erase(cpos, cend - cpos);
						}
						if (!cp_opts.empty()) cp_opts += ",";
						cp_opts += "checkpoint=enable";
						if (mount(Decrypt_Data->Decrypted_Block_Device.c_str(),
								  Decrypt_Data->Mount_Point.c_str(), "f2fs",
								  MS_REMOUNT | Decrypt_Data->Mount_Flags,
								  cp_opts.c_str()) == 0) {
							LOGINFO("f2fs checkpoint committed on /data (post metadata decrypt)\n");
						} else {
							LOGINFO("f2fs checkpoint commit failed on /data: %s\n", strerror(errno));
						}
					}
					if (!Decrypt_Data->Decrypt_FBE_DE()) {
						LOGERR("Unable to decrypt FBE device\n");
					}
					// Intentionally no MTP restart here: Disable_MTP() pulses
					// sys.usb.config through "none", which stops adbd and
					// unbinds UDC, killing adb for the whole password-screen
					// period for zero benefit (/data/media is unreadable
					// while FBE is locked). Stable builds run with
					// tw_mtp_enabled=0 anyway (OF_ADVANCED_SECURITY); the
					// post-user-decrypt restart below picks MTP up after
					// unlock.

				} else {
					LOGINFO("Failed to mount data after metadata decrypt\n");
				}
			} else {
				LOGINFO("Unable to decrypt metadata encryption\n");
			}
			} // end KeyMint service gate
#else
			LOGERR("Metadata FBE decrypt support not present in this TWRP\n");
#endif
		}
		if (Decrypt_Data->Is_FBE) {
			if (DataManager::GetIntValue(TW_CRYPTO_PWTYPE) == 0) {
				if (Decrypt_Device("!") == 0) {
					gui_msg("decrypt_success=Successfully decrypted with default password.");
					DataManager::SetValue(TW_IS_ENCRYPTED, 0);
				} else {
					gui_err("unable_to_decrypt=Unable to decrypt with default password.");
				}
			}
		} else {
			LOGINFO("FBE setup failed. Trying FDE...\n");
// 			Set_Crypto_State();
//			Set_Crypto_Type("block");
//			int password_type = cryptfs_get_password_type();
//			if (password_type == CRYPT_TYPE_DEFAULT) {
//				LOGINFO("Device is encrypted with the default password, attempting to decrypt.\n");
//				if (Decrypt_Device("default_password") == 0) {
//					gui_msg("decrypt_success=Successfully decrypted with default password.");
//					DataManager::SetValue(TW_IS_ENCRYPTED, 0);
//				} else {
//					gui_err("unable_to_decrypt=Unable to decrypt with default password.");
//				}
//			} else {
//				DataManager::SetValue("TW_CRYPTO_TYPE", password_type);
//				DataManager::SetValue("tw_crypto_pwtype_0", password_type);
//			}
		}
	}
	if (Decrypt_Data && (!Decrypt_Data->Is_Encrypted || Decrypt_Data->Is_Decrypted)) {
		Decrypt_Adopted();
	}
#endif
}

void TWPartitionManager::Setup_Settings_Storage_Partition(TWPartition * Part) {
  DataManager::SetValue("tw_settings_path", Part->Storage_Path);
  DataManager::SetValue("tw_storage_path", Part->Storage_Path);
  LOGINFO("Settings storage is '%s'\n", Part->Storage_Path.c_str());
}

void TWPartitionManager::Setup_Android_Secure_Location(TWPartition* Part) {
	if (Part->Has_Android_Secure)
		Part->Setup_AndSec();
	else if (!datamedia)
		Part->Setup_AndSec();
}

void TWPartitionManager::Fox_Set_Dynamic_Partition_Props() {
  	if (Get_Super_Status()) {
		if (TWFunc::Fox_Property_Get("fox_dynamic_device") == "0") {
			DataManager::SetValue("fox_dynamic_device", "0");
			TWFunc::Fox_Property_Set("orangefox.super.partition", "false");
			DataManager::SetValue(TW_IS_SUPER, "0");
		}
		else {
			TWFunc::Fox_Property_Set("orangefox.super.partition", "true");
			DataManager::SetValue("fox_dynamic_device", "1");
			DataManager::SetValue(TW_IS_SUPER, "1");
		}
	}
	else {
		TWFunc::Fox_Property_Set("orangefox.super.partition", "false");
		DataManager::SetValue("fox_dynamic_device", "0");
		DataManager::SetValue(TW_IS_SUPER, "0");
	}

  	TWPartition* Part;
  	std::vector < TWPartition * >::iterator iter;
  	for (iter = Partitions.begin(); iter != Partitions.end(); iter++) {
       		//Output_Partition((*iter));
       		Part = *iter;
       		if (Part->Mount_Point == "/vendor") {
		   TWFunc::Fox_Property_Set("orangefox.vendor.mount_point", Part->Mount_Point);
		   TWFunc::Fox_Property_Set("orangefox.vendor.block_device", Part->Actual_Block_Device);
		}
		else if (Part->Mount_Point == "/product") {
		   TWFunc::Fox_Property_Set("orangefox.product.mount_point", Part->Mount_Point);
		   TWFunc::Fox_Property_Set("orangefox.product.block_device", Part->Actual_Block_Device);
		}
		else if (Part->Mount_Point == Get_Android_Root_Path()) {
		   TWFunc::Fox_Property_Set("orangefox.system.mount_point", Part->Mount_Point);
		   TWFunc::Fox_Property_Set("orangefox.system.block_device", Part->Actual_Block_Device);
		}
		else if (Part->Mount_Point == "/super") {
		   TWFunc::Fox_Property_Set("orangefox.super.mount_point", Part->Mount_Point);
		   TWFunc::Fox_Property_Set("orangefox.super.block_device", Part->Actual_Block_Device);
		}
    	}
}

void TWPartitionManager::Output_Partition_Logging(void) {
	std::vector<TWPartition*>::iterator iter;

	printf("\n\nPartition Logs:\n");
	for (iter = Partitions.begin(); iter != Partitions.end(); iter++)
		Output_Partition((*iter));
}

void TWPartitionManager::Output_Partition(TWPartition* Part) {
	unsigned long long mb = 1048576;

	printf("%s | %s | Size: %iMB", Part->Mount_Point.c_str(), Part->Actual_Block_Device.c_str(), (int)(Part->Size / mb));
	if (Part->Can_Be_Mounted) {
		printf(" Used: %iMB Free: %iMB Backup Size: %iMB", (int)(Part->Used / mb), (int)(Part->Free / mb), (int)(Part->Backup_Size / mb));
	}
	printf("\n   Flags: ");
	if (Part->Can_Be_Mounted)
		printf("Can_Be_Mounted ");
	if (Part->Can_Be_Wiped)
		printf("Can_Be_Wiped ");
	if (Part->Use_Rm_Rf)
		printf("Use_Rm_Rf ");
	if (Part->Can_Be_Backed_Up)
		printf("Can_Be_Backed_Up ");
	if (Part->Wipe_During_Factory_Reset)
		printf("Wipe_During_Factory_Reset ");
	if (Part->Wipe_Available_in_GUI)
		printf("Wipe_Available_in_GUI ");
	if (Part->Is_SubPartition)
		printf("Is_SubPartition ");
	if (Part->Has_SubPartition)
		printf("Has_SubPartition ");
	if (Part->Removable)
		printf("Removable ");
	if (Part->Is_Present)
		printf("IsPresent ");
	if (Part->Can_Be_Encrypted)
		printf("Can_Be_Encrypted ");
	if (Part->Is_Encrypted)
		printf("Is_Encrypted ");
	if (Part->Is_Decrypted)
		printf("Is_Decrypted ");
	if (Part->Has_Data_Media)
		printf("Has_Data_Media ");
	if (Part->Can_Encrypt_Backup)
		printf("Can_Encrypt_Backup ");
	if (Part->Use_Userdata_Encryption)
		printf("Use_Userdata_Encryption ");
	if (Part->Has_Android_Secure)
		printf("Has_Android_Secure ");
	if (Part->Is_Storage)
		printf("Is_Storage ");
	if (Part->Is_Settings_Storage)
		printf("Is_Settings_Storage ");
	if (Part->Ignore_Blkid)
		printf("Ignore_Blkid ");
	if (Part->Mount_To_Decrypt)
		printf("Mount_To_Decrypt ");
	if (Part->Can_Flash_Img)
		printf("Can_Flash_Img ");
	if (Part->Is_Adopted_Storage)
		printf("Is_Adopted_Storage ");
	if (Part->SlotSelect)
		printf("SlotSelect ");
	if (Part->Mount_Read_Only)
		printf("Mount_Read_Only ");
	if (Part->Is_Super)
		printf("Is_Super ");
	printf("\n");
	if (!Part->SubPartition_Of.empty())
		printf("   SubPartition_Of: %s\n", Part->SubPartition_Of.c_str());
	if (!Part->Symlink_Path.empty())
		printf("   Symlink_Path: %s\n", Part->Symlink_Path.c_str());
	if (!Part->Symlink_Mount_Point.empty())
		printf("   Symlink_Mount_Point: %s\n", Part->Symlink_Mount_Point.c_str());
	if (!Part->Primary_Block_Device.empty())
		printf("   Primary_Block_Device: %s\n", Part->Primary_Block_Device.c_str());
	if (!Part->Alternate_Block_Device.empty())
		printf("   Alternate_Block_Device: %s\n", Part->Alternate_Block_Device.c_str());
	if (!Part->Decrypted_Block_Device.empty())
		printf("   Decrypted_Block_Device: %s\n", Part->Decrypted_Block_Device.c_str());
	if (!Part->Crypto_Key_Location.empty())
		printf("   Crypto_Key_Location: %s\n", Part->Crypto_Key_Location.c_str());
	if (Part->Length != 0)
		printf("   Length: %i\n", Part->Length);
	if (!Part->Display_Name.empty())
		printf("   Display_Name: %s\n", Part->Display_Name.c_str());
	if (!Part->Storage_Name.empty())
		printf("   Storage_Name: %s\n", Part->Storage_Name.c_str());
	if (!Part->Backup_Path.empty())
		printf("   Backup_Path: %s\n", Part->Backup_Path.c_str());
	if (!Part->Backup_Name.empty())
		printf("   Backup_Name: %s\n", Part->Backup_Name.c_str());
	if (!Part->Backup_Display_Name.empty())
		printf("   Backup_Display_Name: %s\n", Part->Backup_Display_Name.c_str());
	if (!Part->Backup_FileName.empty())
		printf("   Backup_FileName: %s\n", Part->Backup_FileName.c_str());
	if (!Part->Storage_Path.empty())
		printf("   Storage_Path: %s\n", Part->Storage_Path.c_str());
	if (!Part->Current_File_System.empty())
		printf("   Current_File_System: %s\n", Part->Current_File_System.c_str());
	if (!Part->Fstab_File_System.empty())
		printf("   Fstab_File_System: %s\n", Part->Fstab_File_System.c_str());
	if (Part->Format_Block_Size != 0)
		printf("   Format_Block_Size: %lu\n", Part->Format_Block_Size);
	if (!Part->MTD_Name.empty())
		printf("   MTD_Name: %s\n", Part->MTD_Name.c_str());
	printf("   Backup_Method: %s\n", Part->Backup_Method_By_Name().c_str());
	if (Part->Mount_Flags || !Part->Mount_Options.empty())
		printf("   Mount_Flags: %i, Mount_Options: %s\n", Part->Mount_Flags, Part->Mount_Options.c_str());
	if (Part->MTP_Storage_ID)
		printf("   MTP_Storage_ID: %i\n", Part->MTP_Storage_ID);
	if (!Part->Key_Directory.empty())
		printf("   Metadata Key Directory: %s\n", Part->Key_Directory.c_str());
	printf("\n");
}

int TWPartitionManager::Mount_By_Path(string Path, bool Display_Error) {
	std::vector<TWPartition*>::iterator iter;
	int ret = false;
	bool found = false;
	string Local_Path = TWFunc::Get_Root_Path(Path);
	

	if (Local_Path == "/tmp" || Local_Path == "/")
		return true;

	// Fox: runtime dm truth interception — re-add objects for devices
	// mapped after startup (covers ORS/CLI mounts with no GUI refresh).
	Fox_Rescan_Super_Volumes();

  	#ifdef OF_DEVICE_WITHOUT_PERSIST
  	if (Local_Path == "/persist")
      		return false;
  	#endif

	// Iterate through all partitions
	for (iter = Partitions.begin(); iter != Partitions.end(); iter++) {
		if ((*iter)->Mount_Point == Local_Path || (!(*iter)->Symlink_Mount_Point.empty() && (*iter)->Symlink_Mount_Point == Local_Path)) {
			// Fox: same runtime re-resolve as Update_System_Details (covers
			// ORS/CLI mounts that never trigger a details refresh).
			if ((*iter)->Is_Super)
				Prepare_Super_Volume(*iter);
			ret = (*iter)->Mount(Display_Error);
			found = true;
		} else if ((*iter)->Is_SubPartition && (*iter)->SubPartition_Of == Local_Path) {
			(*iter)->Mount(Display_Error);
		}
	}
	if (found) {
		return ret;
	} else if (Display_Error) {
		gui_msg(Msg(msg::kError, "unable_find_part_path=Unable to find partition for path '{1}'")(Local_Path));
	} else {
      		if (Local_Path != "/etc") // don't spam us about "/etc", since it will always exist
			LOGINFO("Mount: Unable to find partition for path '%s'\n", Local_Path.c_str());
	}
	return false;
}

int TWPartitionManager::UnMount_By_Path(string Path, bool Display_Error, int flags) {
	std::vector<TWPartition*>::iterator iter;
	int ret = false;
	bool found = false;
	string Local_Path = TWFunc::Get_Root_Path(Path);
	

  	#ifdef OF_DEVICE_WITHOUT_PERSIST
  	if (Local_Path == "/persist")
      		return false;
  	#endif

	// Iterate through all partitions
	for (iter = Partitions.begin(); iter != Partitions.end(); iter++) {
		if ((*iter)->Mount_Point == Local_Path || (!(*iter)->Symlink_Mount_Point.empty() && (*iter)->Symlink_Mount_Point == Local_Path)) {
			ret = (*iter)->UnMount(Display_Error, flags);
			found = true;
		} else if ((*iter)->Is_SubPartition && (*iter)->SubPartition_Of == Local_Path) {
			(*iter)->UnMount(Display_Error, flags);
		}
	}
	if (found) {
		return ret;
	} else if (Display_Error) {
		gui_msg(Msg(msg::kError, "unable_find_part_path=Unable to find partition for path '{1}'")(Local_Path));
	} else {
		LOGINFO("UnMount: Unable to find partition for path '%s'\n", Local_Path.c_str());
	}
	return false;
}

int TWPartitionManager::Is_Mounted_By_Path(string Path) {
	TWPartition* Part = Find_Partition_By_Path(Path);

	if (Part)
		return Part->Is_Mounted();
	else
		LOGINFO("Is_Mounted: Unable to find partition for path '%s'\n", Path.c_str());
	return false;
}

int TWPartitionManager::Mount_Current_Storage(bool Display_Error) {
	string current_storage_path = DataManager::GetCurrentStoragePath();

	if (Mount_By_Path(current_storage_path, Display_Error)) {
		TWPartition* FreeStorage = Find_Partition_By_Path(current_storage_path);
		if (FreeStorage)
			DataManager::SetValue(TW_STORAGE_FREE_SIZE, (int)(FreeStorage->Free / 1048576LLU));
		return true;
	}
	return false;
}

int TWPartitionManager::Mount_Settings_Storage(bool Display_Error) {
  return Mount_By_Path(DataManager::GetSettingsStoragePath(), Display_Error);
}

TWPartition* TWPartitionManager::Find_Partition_By_Path(const string& Path) {
	std::vector<TWPartition*>::iterator iter;
	string Local_Path = TWFunc::Get_Root_Path(Path);

  	#ifdef OF_DEVICE_WITHOUT_PERSIST
  	if (Local_Path == "/persist")
      		return NULL;
  	#endif

	if (Local_Path == "/system")
		Local_Path = Get_Android_Root_Path();
	for (iter = Partitions.begin(); iter != Partitions.end(); iter++) {
		if ((*iter)->Mount_Point == Local_Path || (!(*iter)->Symlink_Mount_Point.empty() && (*iter)->Symlink_Mount_Point == Local_Path))
			return (*iter);
	}
	return NULL;
}

TWPartition* TWPartitionManager::Find_Partition_By_Block_Device(const string& Block_Device) {
	std::vector<TWPartition*>::iterator iter;

	for (iter = Partitions.begin(); iter != Partitions.end(); iter++) {
		if ((*iter)->Primary_Block_Device == Block_Device || (!(*iter)->Actual_Block_Device.empty() && (*iter)->Actual_Block_Device == Block_Device))
			return (*iter);
	}
	return NULL;
}

int TWPartitionManager::Check_Backup_Name(const std::string& Backup_Name, bool Display_Error, bool Must_Be_Unique) {
	// Check the backup name to ensure that it is the correct size and contains only valid characters
	// and that a backup with that name doesn't already exist
	char backup_name[MAX_BACKUP_NAME_LEN];
	char backup_loc[255], tw_image_dir[255];
	int copy_size;
	int index, cur_char;
	string Backup_Loc;

	copy_size = Backup_Name.size();
	// Check size
	if (copy_size > MAX_BACKUP_NAME_LEN) {
		if (Display_Error)
			gui_err("backup_name_len=Backup name is too long.");
		return -2;
	}

  // Check each character
  strncpy(backup_name, Backup_Name.c_str(), copy_size);
  if (copy_size == 1 && strncmp(backup_name, "0", 1) == 0)
    return 0;			// A "0" (zero) means to use the current timestamp for the backup name
  for (index = 0; index < copy_size; index++)
    {
      cur_char = (int) backup_name[index];
      if (cur_char == 32 || (cur_char >= 48 && cur_char <= 57)
	  || (cur_char >= 65 && cur_char <= 91) || cur_char == 93
	  || cur_char == 95 || (cur_char >= 97 && cur_char <= 123)
	  || cur_char == 125 || cur_char == 45 || cur_char == 46)
	{
	  // These are valid characters
	  // Numbers
	  // Upper case letters
	  // Lower case letters
	  // Space
	  // and -_.{}[]
	}
      else
	{
	  if (Display_Error)
	    gui_msg(Msg
		    (msg::kError,
		     "backup_name_invalid=Backup name '{1}' contains invalid character: '{1}'")
		    (Backup_Name) ((char) cur_char));
	  return -3;
	}
    }

	if (Must_Be_Unique) {
		// Check to make sure that a backup with this name doesn't already exist
		DataManager::GetValue(TW_BACKUPS_FOLDER_VAR, Backup_Loc);
		strcpy(backup_loc, Backup_Loc.c_str());
		sprintf(tw_image_dir,"%s/%s", backup_loc, Backup_Name.c_str());
		if (TWFunc::Path_Exists(tw_image_dir)) {
			if (Display_Error)
				gui_err("backup_name_exists=A backup with that name already exists!");

			return -4;
		}
		// Backup is unique
	}
	// No problems found
	return 0;
}

bool TWPartitionManager::Backup_Partition(PartitionSettings *part_settings) {
	time_t start, stop;
	int use_compression;
	string backup_log = part_settings->Backup_Folder + "/recovery.log";

	if (part_settings->Part == NULL)
		return true;

	DataManager::GetValue(TW_USE_COMPRESSION_VAR, use_compression);

	TWFunc::SetPerformanceMode(true);
	time(&start);

	if (part_settings->Part->Backup(part_settings, &tar_fork_pid)) {
		sync();
		sync();
		string Full_Filename = part_settings->Backup_Folder + "/" + part_settings->Part->Backup_FileName;
		if (!part_settings->adbbackup && part_settings->generate_digest) {
			if (!twrpDigestDriver::Make_Digest(Full_Filename))
				goto backup_error;
		}

		if (part_settings->Part->Has_SubPartition) {
			std::vector<TWPartition*>::iterator subpart;
			TWPartition *parentPart = part_settings->Part;

			for (subpart = Partitions.begin(); subpart != Partitions.end(); subpart++) {
				if ((*subpart)->Can_Be_Backed_Up && (*subpart)->Is_SubPartition && (*subpart)->SubPartition_Of == parentPart->Mount_Point) {
					part_settings->Part = *subpart;
					if (!(*subpart)->Backup(part_settings, &tar_fork_pid)) {
						goto backup_error;
					}
					sync();
					sync();
					string Full_Filename = part_settings->Backup_Folder + "/" + part_settings->Part->Backup_FileName;
					if (!part_settings->adbbackup && part_settings->generate_digest) {
						if (!twrpDigestDriver::Make_Digest(Full_Filename)) {
							goto backup_error;
						}
					}
				}
			}
		}

		time(&stop);
		int backup_time = (int) difftime(stop, start);
		LOGINFO("Partition Backup time: %d\n", backup_time);

		if (part_settings->Part->Backup_Method == BM_FILES) {
			part_settings->file_time += backup_time;
		} else {
			part_settings->img_time += backup_time;

		}

		TWFunc::SetPerformanceMode(false);
		return true;
	}
backup_error:
	Clean_Backup_Folder(part_settings->Backup_Folder);
	TWFunc::copy_file("/tmp/recovery.log", backup_log, 0644);
	tw_set_default_metadata(backup_log.c_str());
	TWFunc::SetPerformanceMode(false);
	return false;
}

void TWPartitionManager::Clean_Backup_Folder(string Backup_Folder) {
	DIR *d = opendir(Backup_Folder.c_str());
	struct dirent *p;
	int r;
	vector<string> ext;

	//extensions we should delete when cleaning
	ext.push_back("win");
	ext.push_back("md5");
	ext.push_back("sha2");
	ext.push_back("info");

	gui_msg("backup_clean=Backup Failed. Cleaning Backup Folder.");

	if (d == NULL) {
		gui_msg(Msg(msg::kError, "error_opening_strerr=Error opening: '{1}' ({2})")(Backup_Folder)(strerror(errno)));
		return;
	}

	while ((p = readdir(d))) {
		if (!strcmp(p->d_name, ".") || !strcmp(p->d_name, ".."))
			continue;

		string path = Backup_Folder + "/" + p->d_name;

		size_t dot = path.find_last_of(".") + 1;
		for (vector<string>::const_iterator i = ext.begin(); i != ext.end(); ++i) {
			if (path.substr(dot) == *i) {
				r = unlink(path.c_str());
				if (r != 0)
					LOGINFO("Unable to unlink '%s: %s'\n", path.c_str(), strerror(errno));
			}
		}
	}
	closedir(d);
}

int TWPartitionManager::Check_Backup_Cancel() {
	return stop_backup.get_value();
}

int TWPartitionManager::Cancel_Backup() {
	string Backup_Folder, Backup_Name, Full_Backup_Path;

	stop_backup.set_value(1);

	if (tar_fork_pid != 0) {
		DataManager::GetValue(TW_BACKUP_NAME, Backup_Name);
		DataManager::GetValue(TW_BACKUPS_FOLDER_VAR, Backup_Folder);
		Full_Backup_Path = Backup_Folder + "/" + Backup_Name;
		LOGINFO("Killing pid: %d\n", tar_fork_pid);
		kill(tar_fork_pid, SIGUSR2);
		while (kill(tar_fork_pid, 0) == 0) {
			usleep(1000);
		}
		LOGINFO("Backup_Run stopped and returning false, backup cancelled.\n");
		LOGINFO("Removing directory %s\n", Full_Backup_Path.c_str());
		TWFunc::removeDir(Full_Backup_Path, false);
		tar_fork_pid = 0;
	}

	return 0;
}

int TWPartitionManager::Run_Backup(bool adbbackup) {
	PartitionSettings part_settings;
	int partition_count = 0, disable_free_space_check = 0, skip_digest = 0;
	string Backup_Name, Backup_List, backup_path;
	unsigned long long total_bytes = 0, free_space = 0;
	TWPartition* storage = NULL;
	struct tm *t;
	time_t seconds, total_start, total_stop;
	size_t start_pos = 0, end_pos = 0;
	stop_backup.set_value(0);
	seconds = time(0);
	t = localtime(&seconds);

	part_settings.img_bytes_remaining = 0;
	part_settings.file_bytes_remaining = 0;
	part_settings.img_time = 0;
	part_settings.file_time = 0;
	part_settings.img_bytes = 0;
	part_settings.file_bytes = 0;
	part_settings.PM_Method = PM_BACKUP;

	part_settings.adbbackup = adbbackup;
	time(&total_start);

	Update_System_Details();

	if (!Mount_Current_Storage(true))
		return false;

	DataManager::GetValue(TW_SKIP_DIGEST_GENERATE_VAR, skip_digest);
	if (skip_digest == 0)
		part_settings.generate_digest = true;
	else
		part_settings.generate_digest = false;

	DataManager::GetValue(TW_BACKUPS_FOLDER_VAR, part_settings.Backup_Folder);
	DataManager::GetValue(TW_BACKUP_NAME, Backup_Name);
	if (Backup_Name == gui_lookup("curr_date", "(Current Date)")) {
		Backup_Name = TWFunc::Get_Current_Date();
	} else if (Backup_Name == gui_lookup("auto_generate", "(Auto Generate)") || Backup_Name == "0" || Backup_Name.empty()) {
		TWFunc::Auto_Generate_Backup_Name();
		DataManager::GetValue(TW_BACKUP_NAME, Backup_Name);
	}

	LOGINFO("Backup Name is: '%s'\n", Backup_Name.c_str());
	part_settings.Backup_Folder = part_settings.Backup_Folder + "/" + Backup_Name;

	LOGINFO("Backup_Folder is: '%s'\n", part_settings.Backup_Folder.c_str());

	LOGINFO("Calculating backup details...\n");
	DataManager::GetValue("tw_backup_list", Backup_List);
	LOGINFO("Backup_List: %s\n", Backup_List.c_str());
	if (!Backup_List.empty()) {
		end_pos = Backup_List.find(";", start_pos);
		while (end_pos != string::npos && start_pos < Backup_List.size()) {
			backup_path = Backup_List.substr(start_pos, end_pos - start_pos);
			LOGINFO("backup_path: %s\n", backup_path.c_str());
			part_settings.Part = Find_Partition_By_Path(backup_path);
			if (part_settings.Part != NULL) {
				partition_count++;
				if (part_settings.Part->Backup_Method == BM_FILES)
					part_settings.file_bytes += part_settings.Part->Backup_Size;
				else
					part_settings.img_bytes += part_settings.Part->Backup_Size;
				if (part_settings.Part->Has_SubPartition) {
					std::vector<TWPartition*>::iterator subpart;

					for (subpart = Partitions.begin(); subpart != Partitions.end(); subpart++) {
						if ((*subpart)->Can_Be_Backed_Up && (*subpart)->Is_Present && (*subpart)->Is_SubPartition && (*subpart)->SubPartition_Of == part_settings.Part->Mount_Point) {
							partition_count++;
							if ((*subpart)->Backup_Method == BM_FILES)
								part_settings.file_bytes += (*subpart)->Backup_Size;
							else
								part_settings.img_bytes += (*subpart)->Backup_Size;
						}
					}
				}
			} else {
				gui_msg(Msg(msg::kError, "unable_to_locate_partition=Unable to locate '{1}' partition for backup calculations.")(backup_path));
			}
			start_pos = end_pos + 1;
			end_pos = Backup_List.find(";", start_pos);
		}
	}

	if (partition_count == 0) {
		gui_msg("no_partition_selected=No partitions selected for backup.");
		return false;
	}
	if (adbbackup) {
		if (twadbbu::Write_ADB_Stream_Header(partition_count) == false) {
			return false;
		}
	}
	total_bytes = part_settings.file_bytes + part_settings.img_bytes;
	ProgressTracking progress(total_bytes);
	part_settings.progress = &progress;

	gui_msg(Msg("total_partitions_backup= * Total number of partitions to back up: {1}")(partition_count));
	gui_msg(Msg("total_backup_size= * Total size of all data: {1}MB")(total_bytes / 1024 / 1024));
	storage = Find_Partition_By_Path(DataManager::GetCurrentStoragePath());
	if (storage != NULL) {
		free_space = storage->Free;
		gui_msg(Msg("available_space= * Available space: {1}MB")(free_space / 1024 / 1024));
	} else {
		gui_err("unable_locate_storage=Unable to locate storage device.");
		return false;
	}

	DataManager::GetValue(TW_DISABLE_FREE_SPACE_VAR, disable_free_space_check);

	if (adbbackup)
		disable_free_space_check = true;

	if (!disable_free_space_check) {
		if (free_space - (32 * 1024 * 1024) < total_bytes) {
			// We require an extra 32MB just in case
			gui_err("no_space=Not enough free space on storage.");
			return false;
		}
	}
	part_settings.img_bytes_remaining = part_settings.img_bytes;
	part_settings.file_bytes_remaining = part_settings.file_bytes;

	gui_msg("backup_started=[BACKUP STARTED]");

	int is_decrypted = 0;
	int is_encrypted = 0;

	DataManager::GetValue(TW_IS_DECRYPTED, is_decrypted);
	DataManager::GetValue(TW_IS_ENCRYPTED, is_encrypted);
	if (!adbbackup || (!is_encrypted || (is_encrypted && is_decrypted))) {
		gui_msg(Msg("backup_folder= * Backup Folder: {1}")(part_settings.Backup_Folder));
		if (!TWFunc::Create_Dir_Recursive(part_settings.Backup_Folder, 0777, AID_MEDIA_RW, AID_MEDIA_RW)) {
			gui_err("fail_backup_folder=Failed to make backup folder.");
			return false;
		}
	}


	DataManager::SetProgress(0.0);

	start_pos = 0;
	end_pos = Backup_List.find(";", start_pos);
	while (end_pos != string::npos && start_pos < Backup_List.size()) {
		if (stop_backup.get_value() != 0)
			return -1;
		backup_path = Backup_List.substr(start_pos, end_pos - start_pos);
		part_settings.Part = Find_Partition_By_Path(backup_path);
		if (part_settings.Part != NULL) {
// Fox: internal storage MAY be backed up onto itself — Backup_Tar
// excludes the running backup folder from the tar walk, so the
// output can never recurse into itself (replaces the 2018 hard
// FATAL, which predates that guard).
       		if ((strstr(backup_path.c_str(), "/storage")) || (strstr(backup_path.c_str(), "/data/media/0")))
         	{
           	   if (strstr(part_settings.Backup_Folder.c_str(), "data/media/0"))
              		{
                	   gui_msg("fox_internal_q1=OrangeFox - Internal Storage - take care!");
                	   LOGINFO("Fox: internal-storage backup destination is inside the source; the running backup folder is excluded from the archive.\n");
              		}
              		   else gui_msg("fox_internal_q1=OrangeFox - Internal Storage - take care!");
         	}
			if (!Backup_Partition(&part_settings))
				return false;
		} else {
			gui_msg(Msg(msg::kError, "unable_to_locate_partition=Unable to locate '{1}' partition for backup calculations.")(backup_path));
		}
		start_pos = end_pos + 1;
		end_pos = Backup_List.find(";", start_pos);
	}

	// Average BPS
	if (part_settings.img_time == 0)
		part_settings.img_time = 1;
	if (part_settings.file_time == 0)
		part_settings.file_time = 1;
	int img_bps = (int)part_settings.img_bytes / (int)part_settings.img_time;
	unsigned long long file_bps = part_settings.file_bytes / (int)part_settings.file_time;

	string backup_log = part_settings.Backup_Folder + "/recovery.log";
	TWFunc::copy_file("/tmp/recovery.log", backup_log, 0644);
	tw_set_default_metadata(backup_log.c_str());

	uint64_t actual_backup_size_bytes;
	if (!adbbackup) {
		TWExclude twe;
		actual_backup_size_bytes = twe.Get_Folder_Size(part_settings.Backup_Folder);
	} else
		actual_backup_size_bytes = part_settings.file_bytes + part_settings.img_bytes;


	time(&total_stop);
	int total_time = (int) difftime(total_stop, total_start);
	if (total_time < 1)
		total_time = 1;

	uint64_t actual_backup_size = actual_backup_size_bytes / (1024LLU * 1024LLU);
	gui_msg(Msg("total_backed_size=[{1} MB TOTAL BACKED UP]")(actual_backup_size));


	if (part_settings.file_bytes != 0)
		gui_msg(Msg("avg_backup_fs=Average backup rate for file systems: {1} MB/sec")(file_bps / (1024 * 1024)));
	if (part_settings.img_bytes != 0)
		gui_msg(Msg("avg_backup_img=Average backup rate for imaged drives: {1} MB/sec")(img_bps / (1024 * 1024)));

	int prev_img_bps = 0, use_compression = 0;
	unsigned long long prev_file_bps = 0;
	DataManager::GetValue(TW_BACKUP_AVG_IMG_RATE, prev_img_bps);
	img_bps += (prev_img_bps * 4);
	img_bps /= 5;

	DataManager::GetValue(TW_USE_COMPRESSION_VAR, use_compression);
	if (use_compression)
		DataManager::GetValue(TW_BACKUP_AVG_FILE_COMP_RATE, prev_file_bps);
	else
		DataManager::GetValue(TW_BACKUP_AVG_FILE_RATE, prev_file_bps);
	file_bps += (prev_file_bps * 4);
	file_bps /= 5;

	DataManager::SetValue(TW_BACKUP_AVG_IMG_RATE, img_bps);
	if (use_compression)
		DataManager::SetValue(TW_BACKUP_AVG_FILE_COMP_RATE, file_bps);
	else
		DataManager::SetValue(TW_BACKUP_AVG_FILE_RATE, file_bps);

	Update_System_Details();
	UnMount_Main_Partitions();
	gui_msg(Msg(msg::kHighlight, "backup_completed=[BACKUP COMPLETED IN {1} SECONDS]")(total_time)); // the end

	if (part_settings.adbbackup) {
		if (twadbbu::Write_ADB_Stream_Trailer() == false) {
			return false;
		}
	}
	part_settings.adbbackup = false;
	DataManager::SetValue("tw_enable_adb_backup", 0);
	return true;
}

bool TWPartitionManager::Restore_Partition(PartitionSettings *part_settings) {
	time_t Start, Stop;

	if (part_settings->adbbackup) {
		std::string partName = part_settings->Part->Backup_Name + "." + part_settings->Part->Current_File_System + ".win";
		LOGINFO("setting backup name: %s\n", partName.c_str());
		part_settings->Part->Set_Backup_FileName(part_settings->Part->Backup_Name + "." + part_settings->Part->Current_File_System + ".win");
	}

	TWFunc::SetPerformanceMode(true);

	time(&Start);

	if (!part_settings->Part->Restore(part_settings)) {
		TWFunc::SetPerformanceMode(false);
		return false;
	}
	if (part_settings->Part->Has_SubPartition && !part_settings->adbbackup) {
		std::vector<TWPartition*>::iterator subpart;
		TWPartition *parentPart = part_settings->Part;

		for (subpart = Partitions.begin(); subpart != Partitions.end(); subpart++) {
			part_settings->Part = *subpart;
			if ((*subpart)->Is_SubPartition && (*subpart)->SubPartition_Of == parentPart->Mount_Point) {
				part_settings->Part = (*subpart);
				part_settings->Part->Set_Backup_FileName(part_settings->Part->Backup_Name + "." + part_settings->Part->Current_File_System + ".win");
				if (!(*subpart)->Restore(part_settings)) {
					TWFunc::SetPerformanceMode(false);
					return false;
				}
			}
		}
	}
	time(&Stop);
	TWFunc::SetPerformanceMode(false);
	gui_msg(Msg("restore_part_done=[{1} done ({2} seconds)]")(part_settings->Part->Backup_Display_Name)((int)difftime(Stop, Start)));

	return true;
}

int TWPartitionManager::Run_Restore(const string& Restore_Name) {
	PartitionSettings part_settings;
	int check_digest;

	time_t rStart, rStop;
	time(&rStart);
	string Restore_List, restore_path;
	size_t start_pos = 0, end_pos;

	part_settings.Backup_Folder = Restore_Name;
	part_settings.Part = NULL;
	part_settings.partition_count = 0;
	part_settings.total_restore_size = 0;
	part_settings.adbbackup = false;
	part_settings.PM_Method = PM_RESTORE;

	gui_msg("restore_started=[RESTORE STARTED]");
	gui_msg(Msg("restore_folder=Restore folder: '{1}'")(Restore_Name));

	if (!Mount_Current_Storage(true))
		return false;

	DataManager::GetValue(TW_SKIP_DIGEST_CHECK_VAR, check_digest);
	if (check_digest > 0) {
		// Check Digest files first before restoring to ensure that all of them match before starting a restore
		TWFunc::GUI_Operation_Text(TW_VERIFY_DIGEST_TEXT, gui_parse_text("{@verifying_digest}"));
		gui_msg("verifying_digest=Verifying Digest");
	} else {
		gui_msg("skip_digest=Skipping Digest check based on user setting.");
	}
	gui_msg("calc_restore=Calculating restore details...");
	DataManager::GetValue("tw_restore_selected", Restore_List);

	if (!Restore_List.empty()) {
		end_pos = Restore_List.find(";", start_pos);
		while (end_pos != string::npos && start_pos < Restore_List.size()) {
			restore_path = Restore_List.substr(start_pos, end_pos - start_pos);
			part_settings.Part = Find_Partition_By_Path(restore_path);
			if (part_settings.Part != NULL) {
				if (part_settings.Part->Mount_Read_Only) {
					gui_msg(Msg(msg::kError, "restore_read_only=Cannot restore {1} -- mounted read only.")(part_settings.Part->Backup_Display_Name));
					return false;
				}

				string Full_Filename = part_settings.Backup_Folder + "/" + part_settings.Part->Backup_FileName;

				if (tw_get_default_metadata(Get_Android_Root_Path().c_str()) != 0) {
					gui_msg(Msg(msg::kWarning, "restore_system_context=Unable to get default context for {1} -- Android may not boot.")(Get_Android_Root_Path()));
				}

				if (check_digest > 0 && !twrpDigestDriver::Check_Digest(Full_Filename))
					return false;
				part_settings.partition_count++;
				part_settings.total_restore_size += part_settings.Part->Get_Restore_Size(&part_settings);
				if (part_settings.Part->Has_SubPartition) {
					TWPartition *parentPart = part_settings.Part;
					std::vector<TWPartition*>::iterator subpart;

					for (subpart = Partitions.begin(); subpart != Partitions.end(); subpart++) {
						part_settings.Part = *subpart;
						if ((*subpart)->Is_SubPartition && (*subpart)->SubPartition_Of == parentPart->Mount_Point) {
							if (check_digest > 0 && !twrpDigestDriver::Check_Digest(Full_Filename))
								return false;
							part_settings.total_restore_size += (*subpart)->Get_Restore_Size(&part_settings);
						}
					}
				}
			} else {
				gui_msg(Msg(msg::kError, "restore_unable_locate=Unable to locate '{1}' partition for restoring.")(restore_path));
			}
			start_pos = end_pos + 1;
			end_pos = Restore_List.find(";", start_pos);
		}
	}

	if (part_settings.partition_count == 0) {
		gui_err("no_part_restore=No partitions selected for restore.");
		return false;
	}

	gui_msg(Msg("restore_part_count=Restoring {1} partitions...")(part_settings.partition_count));
	gui_msg(Msg("total_restore_size=Total restore size is {1}MB")(part_settings.total_restore_size / 1048576));
	DataManager::SetProgress(0.0);
	ProgressTracking progress(part_settings.total_restore_size);
	part_settings.progress = &progress;

	start_pos = 0;
	Unlock_Block_Partitions();
	if (!Restore_List.empty()) {
		end_pos = Restore_List.find(";", start_pos);
		while (end_pos != string::npos && start_pos < Restore_List.size()) {
			restore_path = Restore_List.substr(start_pos, end_pos - start_pos);

			part_settings.Part = Find_Partition_By_Path(restore_path);
			if (part_settings.Part != NULL) {
				part_settings.partition_count++;
				if (!Restore_Partition(&part_settings))
					return false;
			} else {
				gui_msg(Msg(msg::kError, "restore_unable_locate=Unable to locate '{1}' partition for restoring.")(restore_path));
			}
			start_pos = end_pos + 1;
			end_pos = Restore_List.find(";", start_pos);
		}
	}
	TWFunc::GUI_Operation_Text(TW_UPDATE_SYSTEM_DETAILS_TEXT, gui_parse_text("{@updating_system_details}"));
	tw_set_default_metadata(Get_Android_Root_Path().c_str());
	UnMount_By_Path(Get_Android_Root_Path(), false);
	Update_System_Details();
	UnMount_Main_Partitions();
	time(&rStop);
	gui_msg(Msg(msg::kHighlight, "restore_completed=[RESTORE COMPLETED IN {1} SECONDS]")((int)difftime(rStop,rStart)));
	TWPartition* Decrypt_Data = Find_Partition_By_Path("/data");
	if (Decrypt_Data && Decrypt_Data->Is_Encrypted)
		gui_print_color("warning", "It is recommended to reboot Android once after first boot.");
	DataManager::SetValue("tw_file_progress", "");

	return true;
}

void TWPartitionManager::Set_Restore_Files(string Restore_Name) {
	// Start with the default values
	string Restore_List;
	bool get_date = true, check_encryption = true;
	bool adbbackup = false;

	DataManager::SetValue("tw_restore_encrypted", 0);
	if (twadbbu::Check_ADB_Backup_File(Restore_Name)) {
		vector<string> adb_files;
		adb_files = twadbbu::Get_ADB_Backup_Files(Restore_Name);
		for (unsigned int i = 0; i < adb_files.size(); ++i) {
			string adb_restore_file = adb_files.at(i);
			std::size_t pos = adb_restore_file.find_first_of(".");
			std::string path = "/" + adb_restore_file.substr(0, pos);
			Restore_List = path + ";";
			TWPartition* Part = Find_Partition_By_Path(path);
			Part->Backup_FileName = TWFunc::Get_Filename(adb_restore_file);
			adbbackup = true;
		}
		DataManager::SetValue("tw_enable_adb_backup", 1);
	}
	else {
		DIR* d;
		d = opendir(Restore_Name.c_str());
		if (d == NULL)
		{
			gui_msg(Msg(msg::kError, "error_opening_strerr=Error opening: '{1}' ({2})")(Restore_Name)(strerror(errno)));
			return;
		}

		struct dirent* de;
		while ((de = readdir(d)) != NULL)
		{
			// Strip off three components
			char str[256];
			char* label;
			char* fstype = NULL;
			char* extn = NULL;
			char* ptr;

			strcpy(str, de->d_name);
			if (strlen(str) <= 2)
				continue;

			if (get_date) {
				char file_path[255];
				struct stat st;

				strcpy(file_path, Restore_Name.c_str());
				strcat(file_path, "/");
				strcat(file_path, str);
				stat(file_path, &st);
				string backup_date = ctime((const time_t*)(&st.st_mtime));
				DataManager::SetValue(TW_RESTORE_FILE_DATE, backup_date);
				get_date = false;
			}

			label = str;
			ptr = label;
			while (*ptr && *ptr != '.')	 ptr++;
			if (*ptr == '.')
			{
				*ptr = 0x00;
				ptr++;
				fstype = ptr;
			}
			while (*ptr && *ptr != '.')	 ptr++;
			if (*ptr == '.')
			{
				*ptr = 0x00;
				ptr++;
				extn = ptr;
			}

			if (fstype == NULL || extn == NULL || strcmp(fstype, "log") == 0) continue;
			int extnlength = strlen(extn);
			if (extnlength != 3 && extnlength != 6) continue;
			if (extnlength >= 3 && strncmp(extn, "win", 3) != 0) continue;
			//if (extnlength == 6 && strncmp(extn, "win000", 6) != 0) continue;

			if (check_encryption) {
				string filename = Restore_Name + "/";
				filename += de->d_name;
				if (TWFunc::Get_File_Type(filename) == 2) {
					LOGINFO("'%s' is encrypted\n", filename.c_str());
					DataManager::SetValue("tw_restore_encrypted", 1);
				}
			}
			if (extnlength == 6 && strncmp(extn, "win000", 6) != 0) continue;

			TWPartition* Part = Find_Partition_By_Path(label);
			if (Part == NULL)
			{
				gui_msg(Msg(msg::kError, "unable_locate_part_backup_name=Unable to locate partition by backup name: '{1}'")(label));
				continue;
			}

			Part->Backup_FileName = de->d_name;
			if (strlen(extn) > 3) {
				Part->Backup_FileName.resize(Part->Backup_FileName.size() - strlen(extn) + 3);
			}

			if (!Part->Is_SubPartition) {
				if (Part->Backup_Path == Get_Android_Root_Path())
					Restore_List += "/system;";
				else
					Restore_List += Part->Backup_Path + ";";
			}
		}
		closedir(d);
	}

	if (adbbackup) {
		Restore_List = "ADB_Backup;";
		adbbackup = false;
	}

	// Set the final value
	DataManager::SetValue("tw_restore_list", Restore_List);
	DataManager::SetValue("tw_restore_selected", Restore_List);
	return;
}

int TWPartitionManager::Wipe_By_Path(string Path) {
	std::vector<TWPartition*>::iterator iter;
	std::vector < TWPartition * >::iterator iter1;
	int ret = false;
	bool found = false;
	string Local_Path = TWFunc::Get_Root_Path(Path);

	if (Local_Path == "/system")
		Local_Path = Get_Android_Root_Path();
	if (Path == "/cache") {
		TWPartition* cache = Find_Partition_By_Path("/cache");
		if (cache == nullptr) {
			TWPartition* dat = Find_Partition_By_Path("/data");
			if (dat) {
				dat->Wipe_Data_Cache();
				found = true;
			}
		}
	}
	// Iterate through all partitions
	for (iter = Partitions.begin(); iter != Partitions.end(); iter++) {
		if ((*iter)->Mount_Point == Local_Path || (!(*iter)->Symlink_Mount_Point.empty() && (*iter)->Symlink_Mount_Point == Local_Path)) {
			// iterate through all partitions since some legacy devices uses other partitions as vendor causes issues while wiping
			(*iter)->Find_Actual_Block_Device();
			for (iter1 = Partitions.begin (); iter1 != Partitions.end (); iter1++)
			{
				(*iter1)->Find_Actual_Block_Device();
				if ((*iter)->Actual_Block_Device == (*iter1)->Actual_Block_Device && (*iter)->Mount_Point != (*iter1)->Mount_Point)
					(*iter1)->UnMount(false);
			}
			if (Path == "/and-sec")
				ret = (*iter)->Wipe_AndSec();
			else
				ret = (*iter)->Wipe();
			found = true;
		} else if ((*iter)->Is_SubPartition && (*iter)->SubPartition_Of == Local_Path) {
			(*iter)->Wipe();
		}
	}
	if (found) {
		return ret;
	} else
		gui_msg(Msg(msg::kError, "unable_find_part_path=Unable to find partition for path '{1}'")(Local_Path));
	return false;
}

int TWPartitionManager::Wipe_By_Path(string Path, string New_File_System) {
	std::vector<TWPartition*>::iterator iter;
	int ret = false;
	bool found = false;
	string Local_Path = TWFunc::Get_Root_Path(Path);

	// Iterate through all partitions
	for (iter = Partitions.begin(); iter != Partitions.end(); iter++) {
		if ((*iter)->Mount_Point == Local_Path || (!(*iter)->Symlink_Mount_Point.empty() && (*iter)->Symlink_Mount_Point == Local_Path)) {
			if (Path == "/and-sec")
				ret = (*iter)->Wipe_AndSec();
			else
				ret = (*iter)->Wipe(New_File_System);
			found = true;
		} else if ((*iter)->Is_SubPartition && (*iter)->SubPartition_Of == Local_Path) {
			(*iter)->Wipe(New_File_System);
		}
	}
	if (found) {
		return ret;
	} else
		gui_msg(Msg(msg::kError, "unable_find_part_path=Unable to find partition for path '{1}'")(Local_Path));
	return false;
}

int TWPartitionManager::Factory_Reset(void) {
	std::vector<TWPartition*>::iterator iter;
	int ret = true;

	for (iter = Partitions.begin(); iter != Partitions.end(); iter++) {
		if ((*iter)->Wipe_During_Factory_Reset && (*iter)->Is_Present) {
#ifdef TW_OEM_BUILD
			if ((*iter)->Mount_Point == "/data") {
				if (!(*iter)->Wipe_Encryption())
					ret = false;
			} else {
#endif
				if (!(*iter)->Wipe())
					ret = false;
#ifdef TW_OEM_BUILD
			}
#endif
		} else if ((*iter)->Has_Android_Secure) {
			if (!(*iter)->Wipe_AndSec())
				ret = false;
		}
	}
	TWFunc::check_and_run_script("/system/bin/factoryreset.sh", "Factory Reset Script");
	return ret;
}

int TWPartitionManager::Wipe_Dalvik_Cache(void) {
	struct stat st;
	vector <string> dir;

	if (!Mount_By_Path("/data", true))
		return false;

	dir.push_back("/data/dalvik-cache");

	std::string cacheDir = TWFunc::get_log_dir();
	if (cacheDir == CACHE_LOGS_DIR) {
		if (!PartitionManager.Mount_By_Path(CACHE_LOGS_DIR, false)) {
			LOGINFO("Unable to mount %s for wiping cache.\n", CACHE_LOGS_DIR);
		}
		dir.push_back(cacheDir + "dalvik-cache");
		dir.push_back(cacheDir + "/dc");
	}

	TWPartition* sdext = Find_Partition_By_Path("/sd-ext");
	if (sdext && sdext->Is_Present && sdext->Mount(false))
	{
		if (stat("/sd-ext/dalvik-cache", &st) == 0)
		{
			dir.push_back("/sd-ext/dalvik-cache");
		}
	}

	if (cacheDir == CACHE_LOGS_DIR) {
		gui_msg("wiping_cache_dalvik=Wiping Dalvik Cache Directories...");
	} else {
		gui_msg("wiping_dalvik=Wiping Dalvik Directory...");
	}
	for (unsigned i = 0; i < dir.size(); ++i) {
		if (stat(dir.at(i).c_str(), &st) == 0) {
			TWFunc::removeDir(dir.at(i), false);
			gui_msg(Msg("cleaned=Cleaned: {1}...")(dir.at(i)));
		}
	}

	if (cacheDir == CACHE_LOGS_DIR) {
		gui_msg("cache_dalvik_done=-- Dalvik Cache Directories Wipe Complete!");
	} else {
		gui_msg("dalvik_done=-- Dalvik Directory Wipe Complete!");
	}

	return true;
}

int TWPartitionManager::Wipe_Rotate_Data(void) {
	if (!Mount_By_Path("/data", true))
		return false;

	unlink("/data/misc/akmd*");
	unlink("/data/misc/rild*");
	gui_print("Rotation data wiped.\n");
	return true;
}

int TWPartitionManager::Wipe_Battery_Stats(void) {
	struct stat st;

	if (!Mount_By_Path("/data", true))
		return false;

	if (0 != stat("/data/system/batterystats.bin", &st)) {
		gui_print("No Battery Stats Found. No Need To Wipe.\n");
	} else {
		remove("/data/system/batterystats.bin");
		gui_print("Cleared battery stats.\n");
	}
	return true;
}

int TWPartitionManager::Wipe_Android_Secure(void) {
	std::vector<TWPartition*>::iterator iter;
	int ret = false;
	bool found = false;

	// Iterate through all partitions
	for (iter = Partitions.begin(); iter != Partitions.end(); iter++) {
		if ((*iter)->Has_Android_Secure) {
			ret = (*iter)->Wipe_AndSec();
			found = true;
		}
	}
	if (found) {
		return ret;
	} else {
		gui_err("no_andsec=No android secure partitions found.");
	}
	return false;
}

// check and update any necessary props before formatting /data
static void Update_Encryption_Props_Before_Format() {
	bool Display_Error = false;
	TWPartition* ven = PartitionManager.Find_Partition_By_Path("/vendor");
	TWPartition* odm = PartitionManager.Find_Partition_By_Path("/odm");
	if (ven || odm) {
		if (ven) ven->Mount(Display_Error);
		if (odm) odm->Mount(Display_Error);

		Process_ResetProps(ven, odm);

		if (odm) odm->UnMount(Display_Error);
		if (ven) ven->UnMount(Display_Error);
	}
}

// Fox: stock first-stage fstab parsing for /data (multi-device geometry).
// The universal payload ships per-family recovery.fstab snapshots that drift
// (vendor DFE edits, generation differences), while the booted slot's stock
// first_stage_ramdisk always carries the exact fstab.<family> the firmware
// was built with. Parse the live /data line instead of hardcoding names:
// device=zoned|exp|exp_alias:<path> entries form the multi-device set that
// teardown must remove and mkfs must be told about (fs_mgr_format.cpp
// mirror). Empty set = legacy single-device /data: callers keep the old
// path untouched, so pre-Tensor-G6 families see zero behavior change.
struct FoxDataDevices {
	bool valid = false;   // a /data fstab line was found
	bool is_zoned = false;
	bool has_exp = false; // any surviving non-zoned member: true multi-device set
	bool has_unknown = false; // unknown device= kind seen: fail closed, never guess
	int declared_exp = 0; // non-zoned device= entries before access filtering
	std::vector<std::string> devices;  // access()-checked user_devices
	std::vector<int> aliased;          // 1 for exp_alias entries
	std::vector<int> zoned;            // 1 for the zoned companion (never discarded)
};

static FoxDataDevices FoxParseStockDataDevices(void);
static bool FoxQuiesceDataStack(const FoxDataDevices& dd);
static bool FoxRemoveDataMappings(const FoxDataDevices& dd);
static bool FoxFormatDataStock(TWPartition* dat, TWPartition* metadata, const FoxDataDevices& dd,
	bool dm_live, bool* went_stock_route);

int TWPartitionManager::Format_Data(void) {
	if (TWFunc::Block_Operations_Until_Reboot())
		return false;
	// Fox (multi-device /data): fail closed, never guess. A missing or
	// ambiguous stock fstab, or a declared exp set with zero surviving
	// nodes (broken ueventd/tree), refuses the format loudly. Legacy
	// single-device flow runs only on a positively clean parse, never as
	// a fallback for an unscannable multi-device unit.
	FoxDataDevices fox_dd = FoxParseStockDataDevices();
	if (!fox_dd.valid) {
		gui_err("format_data_disabled=Cannot read the stock userdata layout; Format Data refused rather than guessing.");
		LOGERR("FoxFstab: no usable stock fstab — refusing Format Data (fail closed)\n");
		return false;
	}
	if (fox_dd.declared_exp > 0 && !fox_dd.has_exp) {
		gui_err("format_data_disabled=Declared userdata devices are missing; Format Data refused rather than guessing.");
		LOGERR("FoxFstab: %d exp device(s) declared but none present — refusing Format Data (fail closed)\n",
			fox_dd.declared_exp);
		return false;
	}
	TWPartition* dat = Find_Partition_By_Path("/data");
	TWPartition* metadata = Find_Partition_By_Path("/metadata");
	bool ret = false;
	if (metadata != NULL)
		metadata->UnMount(false);

	if (dat != NULL) {
		if (fox_dd.has_exp) {
			// Fox: multi-device /data (zoned/exp set parsed from the stock
			// fstab). Decrypted (live dm stack) = route (a-dm), exactly
			// like the legacy Pixel-8 flow: mkfs through the live crypto
			// stack, keys survive in /metadata, /data stays usable
			// in-session. Locked/DFE (no stack) = route (b): discard + key
			// wipe, vold provisions on next boot. Either way the user
			// sees success; the log shows which route built /data.
			// MTP state is saved/restored: the routes need the holders
			// gone, but must not flip a deliberately disabled MTP back
			// on (security builds keep it off).
#ifdef TW_HAS_MTP
			bool mtp_was_on = is_MTP_Enabled();
			if (mtp_was_on)
				Disable_MTP();
#else
			Disable_MTP();
#endif
			bool dm_live = dat->FoxHasLiveCryptoStack();
			bool went_stock_route = false;
			ret = FoxQuiesceDataStack(fox_dd)
				&& FoxFormatDataStock(dat, metadata, fox_dd, dm_live, &went_stock_route);
			if (went_stock_route)
				dat->Can_Be_Mounted = false;
#ifdef TW_HAS_MTP
			if (mtp_was_on)
				Enable_MTP();
#else
			Enable_MTP();
#endif
		} else {
		#ifdef OF_REFRESH_ENCRYPTION_PROPS_BEFORE_FORMAT
		Update_Encryption_Props_Before_Format(); // call here, because it must run before Unmap_Super_Devices is executed
		#endif
		if (android::base::GetBoolProperty("ro.virtual_ab.enabled", false)) {
#ifndef TW_EXCLUDE_APEX
			twrpApex apex;
			apex.Unmount();
#endif
			if (metadata != NULL)
				metadata->Mount(true);
			if (!Check_Pending_Merges())
				return false;
		}
		ret = dat->Wipe_Encryption();
		}
	} else {
		gui_msg(Msg(msg::kError, "unable_to_locate=Unable to locate {1}.")("/data"));
		return false;
	}

	if (ret) {
		#ifdef OF_WIPE_METADATA_AFTER_DATAFORMAT
		usleep(2048);
		Wipe_By_Path("/metadata");
		usleep(2048);
		#endif
		TWFunc::check_and_run_script(TW_FORMAT_DATA_SCRIPT, "Format Data Script");
	}
	return ret;
}

int TWPartitionManager::Wipe_Media_From_Data(void) {
	TWPartition* dat = Find_Partition_By_Path("/data");

	if (dat != NULL) {
		if (!dat->Has_Data_Media) {
			LOGERR("This device does not have /data/media\n");
			return false;
		}
		if (!dat->Mount(true))
			return false;

		gui_msg("wiping_datamedia=Wiping internal storage -- /data/media...");
		Remove_MTP_Storage(dat->MTP_Storage_ID);
		TWFunc::removeDir("/data/media", false);
		dat->Recreate_Media_Folder();
		Add_MTP_Storage(dat->MTP_Storage_ID);
		return true;
	} else {
		gui_msg(Msg(msg::kError, "unable_to_locate=Unable to locate {1}.")("/data"));
		return false;
	}
	return false;
}

int TWPartitionManager::Repair_By_Path(string Path, bool Display_Error) {
	std::vector<TWPartition*>::iterator iter;
	int ret = false;
	bool found = false;
	string Local_Path = TWFunc::Get_Root_Path(Path);

	if (Local_Path == "/tmp" || Local_Path == "/")
		return true;

	// Iterate through all partitions
	for (iter = Partitions.begin(); iter != Partitions.end(); iter++) {
		if ((*iter)->Mount_Point == Local_Path || (!(*iter)->Symlink_Mount_Point.empty() && (*iter)->Symlink_Mount_Point == Local_Path)) {
			ret = (*iter)->Repair();
			found = true;
		} else if ((*iter)->Is_SubPartition && (*iter)->SubPartition_Of == Local_Path) {
			(*iter)->Repair();
		}
	}
	if (found) {
		return ret;
	} else if (Display_Error) {
		gui_msg(Msg(msg::kError, "unable_find_part_path=Unable to find partition for path '{1}'")(Local_Path));
	} else {
		LOGINFO("Repair: Unable to find partition for path '%s'\n", Local_Path.c_str());
	}
	return false;
}

int TWPartitionManager::Resize_By_Path(string Path, bool Display_Error) {
	std::vector<TWPartition*>::iterator iter;
	int ret = false;
	bool found = false;
	string Local_Path = TWFunc::Get_Root_Path(Path);

	if (Local_Path == "/tmp" || Local_Path == "/")
		return true;

	// Iterate through all partitions
	for (iter = Partitions.begin(); iter != Partitions.end(); iter++) {
		if ((*iter)->Mount_Point == Local_Path || (!(*iter)->Symlink_Mount_Point.empty() && (*iter)->Symlink_Mount_Point == Local_Path)) {
			ret = (*iter)->Resize();
			found = true;
		} else if ((*iter)->Is_SubPartition && (*iter)->SubPartition_Of == Local_Path) {
			(*iter)->Resize();
		}
	}
	if (found) {
		return ret;
	} else if (Display_Error) {
		gui_msg(Msg(msg::kError, "unable_find_part_path=Unable to find partition for path '{1}'")(Local_Path));
	} else {
		LOGINFO("Resize: Unable to find partition for path '%s'\n", Local_Path.c_str());
	}
	return false;
}

// Fox: USB single-owner mount helpers, defined below next to
// Get_Partition_List; Update_System_Details (above their definition
// site) needs them too.
static bool FoxIsUsbOtgDuplicate(bool isSub, const std::string& subOf,
				 const std::string& blkDevice);

void TWPartitionManager::Update_System_Details(void) {
	std::vector<TWPartition*>::iterator iter;
	int data_size = 0;
  	#ifdef OF_REPORT_HARMLESS_MOUNT_ISSUES
  	bool reporter = true;
  	#else
  	bool reporter = false;
  	#endif

  	if (DataManager::GetIntValue(FOX_RUN_SURVIVAL_BACKUP) != 1)
		gui_msg("update_part_details=Updating partition details...");
	for (iter = Partitions.begin(); iter != Partitions.end(); iter++) {
		// Fox: runtime dm truth interception. First-stage/staging churn
		// (handoff teardown, siw map/unmap, ueventd races) invalidates the
		// dm-N path cached at startup (field case: /vendor stuck at a dead
		// dm-0 while vendor_a lives on dm-5). Re-resolve Is_Super volumes
		// by name on every details refresh — the same resolve TWRP runs at
		// startup — so sizes, mount states and Mount() follow the live
		// mapper state the dm-watch service publishes to /tmp/fox_dm_state.
		// Unresolvable keeps the old path (Mount then fails gracefully).
		if ((*iter)->Is_Super)
			Prepare_Super_Volume(*iter);
		// Fox: single standard OTG path (/usb_otg). vold /auto0-N
		// entries duplicating the otg-usb device are hidden from every
		// list already — never Update_Size (and thus never mount) them
		// either, or the same dirty volume gets TWO exfat-fuse daemons:
		// double init stall and concurrent writers on one exfat.
		// Daemon absent (no otg-usb link) = legacy behavior, no skip.
		// NOTE: no Is_Mounted() probe here on purpose: stat on a dead
		// FUSE mount hangs this thread, and Update_System_Details runs
		// on the UI thread on several paths.
		if (FoxIsUsbOtgDuplicate((*iter)->Is_SubPartition,
					 (*iter)->SubPartition_Of,
					 (*iter)->Primary_Block_Device))
			continue;
		(*iter)->Update_Size(reporter);
		if ((*iter)->Can_Be_Mounted) {
			if ((*iter)->Mount_Point == Get_Android_Root_Path()) {
				int backup_display_size = (int)((*iter)->Backup_Size / 1048576LLU);
				DataManager::SetValue(TW_BACKUP_SYSTEM_SIZE, backup_display_size);
			} else if ((*iter)->Mount_Point == "/data" || (*iter)->Mount_Point == "/datadata") {
				data_size += (int)((*iter)->Backup_Size / 1048576LLU);
			} else if ((*iter)->Mount_Point == "/cache") {
				int backup_display_size = (int)((*iter)->Backup_Size / 1048576LLU);
				DataManager::SetValue(TW_BACKUP_CACHE_SIZE, backup_display_size);
			} else if ((*iter)->Mount_Point == "/sd-ext") {
				int backup_display_size = (int)((*iter)->Backup_Size / 1048576LLU);
				DataManager::SetValue(TW_BACKUP_SDEXT_SIZE, backup_display_size);
				if ((*iter)->Backup_Size == 0) {
					DataManager::SetValue(TW_HAS_SDEXT_PARTITION, 0);
					DataManager::SetValue(TW_BACKUP_SDEXT_VAR, 0);
				} else
					DataManager::SetValue(TW_HAS_SDEXT_PARTITION, 1);
			} else if ((*iter)->Has_Android_Secure) {
				int backup_display_size = (int)((*iter)->Backup_Size / 1048576LLU);
				DataManager::SetValue(TW_BACKUP_ANDSEC_SIZE, backup_display_size);
				if ((*iter)->Backup_Size == 0) {
					DataManager::SetValue(TW_HAS_ANDROID_SECURE, 0);
					DataManager::SetValue(TW_BACKUP_ANDSEC_VAR, 0);
				} else
					DataManager::SetValue(TW_HAS_ANDROID_SECURE, 1);
			} else if ((*iter)->Mount_Point == "/boot") {
				int backup_display_size = (int)((*iter)->Backup_Size / 1048576LLU);
				DataManager::SetValue(TW_BACKUP_BOOT_SIZE, backup_display_size);
				if ((*iter)->Backup_Size == 0) {
					DataManager::SetValue("tw_has_boot_partition", 0);
					DataManager::SetValue(TW_BACKUP_BOOT_VAR, 0);
				} else
					DataManager::SetValue("tw_has_boot_partition", 1);
			}
		} else {
			// Handle unmountable partitions in case we reset defaults
			if ((*iter)->Mount_Point == "/boot") {
				int backup_display_size = (int)((*iter)->Backup_Size / 1048576LLU);
				DataManager::SetValue(TW_BACKUP_BOOT_SIZE, backup_display_size);
				if ((*iter)->Backup_Size == 0) {
					DataManager::SetValue(TW_HAS_BOOT_PARTITION, 0);
					DataManager::SetValue(TW_BACKUP_BOOT_VAR, 0);
				} else
					DataManager::SetValue(TW_HAS_BOOT_PARTITION, 1);
			} else if ((*iter)->Mount_Point == "/recovery") {
				int backup_display_size = (int)((*iter)->Backup_Size / 1048576LLU);
				DataManager::SetValue(TW_BACKUP_RECOVERY_SIZE, backup_display_size);
				if ((*iter)->Backup_Size == 0) {
					DataManager::SetValue(TW_HAS_RECOVERY_PARTITION, 0);
					DataManager::SetValue(TW_BACKUP_RECOVERY_VAR, 0);
				} else
					DataManager::SetValue(TW_HAS_RECOVERY_PARTITION, 1);
			} else if ((*iter)->Mount_Point == "/data") {
				data_size += (int)((*iter)->Backup_Size / 1048576LLU);
			}
		}
	}
  	if (DataManager::GetIntValue(FOX_RUN_SURVIVAL_BACKUP) != 1)
		gui_msg("update_part_details_done=...done");
	DataManager::SetValue(TW_BACKUP_DATA_SIZE, data_size);
	string current_storage_path = DataManager::GetCurrentStoragePath();
	TWPartition* FreeStorage = Find_Partition_By_Path(current_storage_path);
	if (FreeStorage != NULL) {
		// Attempt to mount storage
		if (!FreeStorage->Mount(false)) {
			if (current_storage_path == "/usb_otg")
				LOGINFO("Unable to mount storage ('%s')\n", current_storage_path.c_str());
			else
				gui_msg(Msg(msg::kWarning, "unable_to_mount_storage=Unable to mount storage"));
			DataManager::SetValue(TW_STORAGE_FREE_SIZE, 0);
		} else {
			DataManager::SetValue(TW_STORAGE_FREE_SIZE, (int)(FreeStorage->Free / 1048576LLU));
		}
	} else {
		LOGINFO("Unable to find storage partition '%s'.\n", current_storage_path.c_str());
	}
	if (!Write_Fstab())
		LOGERR("Error creating fstab\n");
	return;
}

void TWPartitionManager::Post_Decrypt(const string& Block_Device) {
	TWPartition* dat = Find_Partition_By_Path("/data");

	if (dat != NULL) {
		// reparse for /cache/recovery/command
		static constexpr const char* COMMAND_FILE = "/data/cache/command";
		if (TWFunc::Path_Exists(COMMAND_FILE)) {
			startupArgs startup;
			std::string content;
			TWFunc::read_file(COMMAND_FILE, content);
			std::vector<std::string> args = {content};
			startup.processRecoveryArgs(args, 0);
		}

		DataManager::SetValue(TW_IS_DECRYPTED, 1);
		dat->Is_Decrypted = true;
		if (!Block_Device.empty()) {
			dat->Decrypted_Block_Device = Block_Device;
			gui_msg(Msg("decrypt_success_dev=Data successfully decrypted, new block device: '{1}'")(Block_Device));
		} else {
			gui_msg("decrypt_success_nodev=Data successfully decrypted");
		}
		property_set("twrp.decrypt.done", "true");

#ifdef TW_POST_DECRYPT_MODULES
		KernelModuleLoader::Load_Post_Decrypt_Modules();
#endif

		dat->Setup_File_System(false);
		if (dat->Ignore_Blkid)
			dat->Current_File_System = dat->Fstab_File_System; // Needed on devices where blkid probing is intentionally disabled
		else
			dat->Check_FS_Type();

		sleep(1); // Sleep for a bit so that the device will be ready

		// Mount only /data
		dat->Symlink_Path = ""; // Not to let it to bind mount /data/media again
		if (!dat->Mount(false)) {
			LOGERR("Unable to mount /data after decryption");
		}
		string bind_path = "";
		if (dat->Has_Data_Media && TWFunc::Path_Exists("/data/media/0"))
			bind_path = "/data/media/0";
		else
			bind_path = "/data/media";

		if (TWFunc::Get_Root_Path(Fox_Home) != dat->Mount_Point) {
			dat->Storage_Path = bind_path;
			dat->Symlink_Path = dat->Storage_Path;
		} else dat->Symlink_Path = bind_path;

		DataManager::SetValue("tw_storage_path", dat->Storage_Path);
		//DataManager::SetValue("tw_settings_path", dat->Symlink_Path);
		DataManager::SetValue("tw_settings_path", Fox_Home);
		LOGINFO("New storage path after decryption: %s\n", dat->Storage_Path.c_str());

		Update_System_Details();
		Output_Partition(dat);
		if (!android::base::StartsWith(dat->Actual_Block_Device, "/dev/block/mmcblk")) {
		if (!dat->Bind_Mount(false))
			LOGERR("Unable to bind mount /sdcard to %s\n", dat->Storage_Path.c_str());
		}
	} else
		LOGERR("Unable to locate data partition.\n");
}

void TWPartitionManager::Parse_Users() {
#ifdef TW_INCLUDE_FBE
	char user_check_result[PROPERTY_VALUE_MAX];
	for (int userId = 0; userId <= 9999; userId++) {
		string prop = "twrp.user." + to_string(userId) + ".decrypt";
		property_get(prop.c_str(), user_check_result, "-1");
		if (strcmp(user_check_result, "-1") != 0) {
			if (userId < 0 || userId > 9999) {
				LOGINFO("Incorrect user id %d\n", userId);
				continue;
			}
			struct users_struct user;
			user.userId = to_string(userId);

			// Attempt to get name of user. Fallback to user ID if this fails.
			std::string path = "/data/system/users/" + to_string(userId) + ".xml";
			int converted = 0;
			if (TWFunc::Get_Android_SDK_Version() > 30 && TWFunc::Path_Exists(path)) {
				if(!TWFunc::Check_Xml_Format(path)) {
					string oldpath = path;
					if (TWFunc::abx_to_xml(path, path)) {
						converted = 1;
						LOGINFO("Android 12+: '%s' has been converted into plain text xml (for user %s).\n", oldpath.c_str(), user.userId.c_str());
					}
					else
						converted = -1;
				}
			}
			if (converted <= 0)
				user.userName = to_string(userId);
			else {
				char* userFile = PageManager::LoadFileToBuffer(path, NULL);
				if (userFile == NULL) {
					user.userName = to_string(userId);
				}
				else {
					xml_document<> *userXml = new xml_document<>();
					userXml->parse<0>(userFile);
					xml_node<>* userNode = userXml->first_node("user");
					if (userNode == nullptr) {
						user.userName = to_string(userId);
					} else {
						xml_node<>* nameNode = userNode->first_node("name");
						if (nameNode == nullptr)
							user.userName = to_string(userId);
						else {
							string userName = nameNode->value();
							user.userName = userName + " (" + to_string(userId) + ")";
						}
					}
				}
			}

			string filename;
			user.type = android::keystore::Get_Password_Type(userId, filename);

			user.isDecrypted = false;
			if (strcmp(user_check_result, "1") == 0)
				user.isDecrypted = true;
			Users_List.push_back(user);
		}
	}
	Check_Users_Decryption_Status();
#endif
}

std::vector<users_struct>* TWPartitionManager::Get_Users_List() {
	return &Users_List;
}

void TWPartitionManager::Mark_User_Decrypted(int userID) {
#ifdef TW_INCLUDE_FBE
	std::vector<users_struct>::iterator iter;
	for (iter = Users_List.begin(); iter != Users_List.end(); iter++) {
		if (atoi((*iter).userId.c_str()) == userID) {
			(*iter).isDecrypted = true;
			string user_prop_decrypted = "twrp.user." + to_string(userID) + ".decrypt";
			property_set(user_prop_decrypted.c_str(), "1");
			break;
		}
	}
	Check_Users_Decryption_Status();
#endif
}

void TWPartitionManager::Check_Users_Decryption_Status() {
#ifdef TW_INCLUDE_FBE
	int all_is_decrypted = 1;
	std::vector<users_struct>::iterator iter;
	for (iter = Users_List.begin(); iter != Users_List.end(); iter++) {
		if (!(*iter).isDecrypted) {
			LOGINFO("User %s is not decrypted.\n", (*iter).userId.c_str());
			all_is_decrypted = 0;
			break;
		}
	}
	if (all_is_decrypted == 1) {
		LOGINFO("All found users are decrypted.\n");
		DataManager::SetValue("tw_all_users_decrypted", "1");
		property_set("twrp.all.users.decrypted", "true");
	} else
		DataManager::SetValue("tw_all_users_decrypted", "0");
#endif
}

void TWPartitionManager::Reset_Users_Decryption_Status() {
#ifdef TW_INCLUDE_FBE
	std::vector<users_struct>::iterator iter;
	for (iter = Users_List.begin(); iter != Users_List.end(); iter++) {
		(*iter).isDecrypted = false;
		string user_prop_decrypted = "twrp.user." + (*iter).userId + ".decrypt";
		property_set(user_prop_decrypted.c_str(), "0");
	}
	DataManager::SetValue("tw_all_users_decrypted", "0");
	property_set("twrp.all.users.decrypted", "false");
	LOGINFO("Reset all users decryption status\n");
#endif
}

int TWPartitionManager::Decrypt_Device(string Password, int user_id) {
#ifdef TW_INCLUDE_CRYPTO
  char crypto_blkdev[PROPERTY_VALUE_MAX];
  std::vector < TWPartition * >::iterator iter;

  // Mount any partitions that need to be mounted for decrypt
  for (iter = Partitions.begin(); iter != Partitions.end(); iter++)
    {
      if ((*iter)->Mount_To_Decrypt)
	{
	  (*iter)->Mount(true);
	}
    }

  property_set("orangefox.mount_to_decrypt", "1");
  Set_Crypto_State();
  Set_Crypto_Type("block");

  if (DataManager::GetIntValue(TW_IS_FBE))
    {
#ifdef TW_INCLUDE_FBE
		if (!Mount_By_Path("/data", true)) // /data has to be mounted for FBE
			return -1;

		bool user_need_decrypt = false;
		std::vector<users_struct>::iterator iter;
		for (iter = Users_List.begin(); iter != Users_List.end(); iter++) {
			if (atoi((*iter).userId.c_str()) == user_id && !(*iter).isDecrypted) {
				user_need_decrypt = true;
			}
		}
		if (!user_need_decrypt && Users_List.empty()) {
			// Fox (pixels): an empty Users_List on an FBE device means the
			// boot-time DE init never completed (twrp.user.N.decrypt props are
			// set by load_all_de_keys, which never ran) - not that there is
			// nothing to decrypt. Retry DE once: a transient boot failure can
			// still heal here (Decrypt_FBE_DE re-parses users itself). If it
			// still fails, report failure instead of the old fake success.
			LOGINFO("User list empty, retrying FBE DE init before user decrypt\n");
			TWPartition* dat = Find_Partition_By_Path("/data");
			if (dat != NULL && dat->Decrypt_FBE_DE()) {
				for (iter = Users_List.begin(); iter != Users_List.end(); iter++) {
					if (atoi((*iter).userId.c_str()) == user_id && !(*iter).isDecrypted) {
						user_need_decrypt = true;
						break;
					}
				}
			}
		}
		if (!user_need_decrypt) {
			if (Users_List.empty()) {
				gui_msg(Msg(msg::kError, "decrypt_fbe_no_de=Cannot decrypt: device keys are unavailable (FBE init failed)."));
				return -1;
			}
			LOGINFO("User %d does not require decryption\n", user_id);
			return 0;
		}

		int retry_count = 10;
		while (!TWFunc::Path_Exists("/data/system/users/gatekeeper.password.key") && --retry_count)
			usleep(2000); // A small sleep is needed after mounting /data to ensure reliable decrypt...maybe because of DE?
		gui_msg(Msg("decrypting_user_fbe=Attempting to decrypt FBE for user {1}...")(user_id));
		// Fox: a profile with a unified lock ("same as device screen lock",
		// e.g. the private space) has a random password of its own; it is
		// opened through user 0, whatever was typed. Typing user 0's
		// password for it would only spend weaver attempts.
		bool unified = user_id != 0 && android::keystore::Is_Unified_Profile(user_id);
		if (unified)
			LOGINFO("User %d uses the screen lock of user 0 (unified lock)\n", user_id);
		if (unified ? android::keystore::Decrypt_User_Unified_Profile(user_id, 0)
				: android::keystore::Decrypt_User(user_id, Password)) {
			gui_msg(Msg("decrypt_user_success_fbe=User {1} Decrypted Successfully")(user_id));
			Mark_User_Decrypted(user_id);
			if (user_id == 0) {
				// When decrypting user 0 also try all other users
				std::vector<users_struct>::iterator iter;
				for (iter = Users_List.begin(); iter != Users_List.end(); iter++) {
					if ((*iter).userId == "0" || (*iter).isDecrypted)
						continue;

					int tmp_user_id = atoi((*iter).userId.c_str());
					gui_msg(Msg("decrypting_user_fbe=Attempting to decrypt FBE for user {1}...")(tmp_user_id));
					// Fox: unified-lock profiles open through user 0 (see above);
					// the others are tried with the same password, then the default one.
					bool tmp_unified = android::keystore::Is_Unified_Profile(tmp_user_id);
					if (tmp_unified)
						LOGINFO("User %d uses the screen lock of user 0 (unified lock)\n", tmp_user_id);
					if (tmp_unified ? android::keystore::Decrypt_User_Unified_Profile(tmp_user_id, 0) :
					(android::keystore::Decrypt_User(tmp_user_id, Password) ||
					(Password != "!" && android::keystore::Decrypt_User(tmp_user_id, "!")))) { // "!" means default password
						gui_msg(Msg("decrypt_user_success_fbe=User {1} Decrypted Successfully")(tmp_user_id));
						Mark_User_Decrypted(tmp_user_id);
					} else {
						gui_msg(Msg("decrypt_user_fail_fbe=Failed to decrypt user {1}")(tmp_user_id));
					}
				}
				Post_Decrypt("");
			}
			if (DataManager::GetIntValue("tw_mtp_enabled") != 0) {
				LOGINFO("Restarting MTP after user decrypt (user %d)\n", user_id);
				Disable_MTP();
				usleep(500000);
				if (!Enable_MTP())
					Disable_MTP();
			}

			// Cache password for auto-decrypt on /data remount (memory only, not persisted)
			DataManager::SetValue("tw_fbe_cached_password", Password);
			LOGINFO("FBE password cached for auto-decrypt on remount\n");

			return 0;
		} else {
			gui_msg(Msg(msg::kError, "decrypt_user_fail_fbe=Failed to decrypt user {1}")(user_id));
		}
#else
      LOGERR("FBE support is not present\n");
#endif
		return -1;
	}

	char isdecrypteddata[PROPERTY_VALUE_MAX];
	property_get("twrp.decrypt.done", isdecrypteddata, "");
	if (strcmp(isdecrypteddata, "true") == 0) {
		LOGINFO("Data has no decryption required\n");
		return 0;
	}

	int pwret = -1;
	pid_t pid = fork();
	if (pid < 0) {
		LOGERR("fork failed\n");
		return -1;
	} else if (pid == 0) {
		// Child process. Fox (pixels): the legacy cryptfs password check is
		// compiled out, so this branch can never genuinely succeed. Exit
		// immediately with failure: falling through would run the parent tail
		// in the child (double logging) and hand the child's action return
		// code to the parent as the decrypt result, faking a later "Data
		// successfully decrypted" off a stale ro.crypto.fs_crypto_blkdev.
		_exit(1);
	} else {
		// Parent
		int status;
		if (TWFunc::Wait_For_Child_Timeout(pid, &status, "Decrypt", 30))
			pwret = -1;
		else
			pwret = WEXITSTATUS(status) ? -1 : 0;
	}

  // Unmount any partitions that were needed for decrypt
  for (iter = Partitions.begin(); iter != Partitions.end(); iter++)
    {
      if ((*iter)->Mount_To_Decrypt)
	{
	  (*iter)->UnMount(false);
	}
    }

  property_set("orangefox.mount_to_decrypt", "0");

  if (pwret != 0)
    {
      gui_err("fail_decrypt=Failed to decrypt data.");
      return -1;
    }

  property_get("ro.crypto.fs_crypto_blkdev", crypto_blkdev, "error");
  if (strcmp(crypto_blkdev, "error") == 0)
    {
      LOGERR("Error retrieving decrypted data block device.\n");
    }
  else
    {
      Post_Decrypt(crypto_blkdev);
    }
  return 0;
#else
  gui_err
    ("no_crypto_support=No crypto support was compiled into this build.");
  return -1;
#endif
  return 1;
}

int TWPartitionManager::Fix_Contexts(void) {
	std::vector<TWPartition*>::iterator iter;
	for (iter = Partitions.begin(); iter != Partitions.end(); iter++) {
		if ((*iter)->Has_Data_Media) {
			if ((*iter)->Mount(true)) {
				if (fixContexts::fixDataMediaContexts((*iter)->Mount_Point) != 0)
					return -1;
			}
		}
	}
	UnMount_Main_Partitions();
	gui_msg("done=Done.");
	return 0;
}

TWPartition* TWPartitionManager::Find_Next_Storage(string Path, bool Exclude_Data_Media) {
	std::vector<TWPartition*>::iterator iter = Partitions.begin();

	if (!Path.empty()) {
		string Search_Path = TWFunc::Get_Root_Path(Path);
		for (; iter != Partitions.end(); iter++) {
			if ((*iter)->Mount_Point == Search_Path) {
				iter++;
				break;
			}
		}
	}

	for (; iter != Partitions.end(); iter++) {
		if (Exclude_Data_Media && (*iter)->Has_Data_Media) {
			// do nothing, do not return this type of partition
		} else if ((*iter)->Is_Storage && (*iter)->Is_Present) {
			return (*iter);
		}
	}

	return NULL;
}

int TWPartitionManager::Open_Lun_File(string Partition_Path, string Lun_File) {
	TWPartition* Part = Find_Partition_By_Path(Partition_Path);

	if (Part == NULL) {
		LOGINFO("Unable to locate '%s' for USB storage mode.\n", Partition_Path.c_str());
		gui_msg(Msg(msg::kError, "unable_find_part_path=Unable to find partition for path '{1}'")(Partition_Path));
		return false;
	}
	LOGINFO("USB mount '%s', '%s' > '%s'\n", Partition_Path.c_str(), Part->Actual_Block_Device.c_str(), Lun_File.c_str());
	if (!Part->UnMount(true) || !Part->Is_Present)
		return false;

	if (!TWFunc::write_to_file(Lun_File, Part->Actual_Block_Device)) {
		LOGERR("Unable to write to ums lunfile '%s': (%s)\n", Lun_File.c_str(), strerror(errno));
		return false;
	}
	return true;
}

int TWPartitionManager::usb_storage_enable(void) {
	char lun_file[255];
	bool has_multiple_lun = false;

	string Lun_File_str = CUSTOM_LUN_FILE;
	size_t found = Lun_File_str.find("%");
	if (found != string::npos) {
		sprintf(lun_file, CUSTOM_LUN_FILE, 1);
		if (TWFunc::Path_Exists(lun_file))
			has_multiple_lun = true;
	}
	mtp_was_enabled = TWFunc::Toggle_MTP(false); // Must disable MTP for USB Storage
	if (!has_multiple_lun) {
		LOGINFO("Device doesn't have multiple lun files, mount current storage\n");
		sprintf(lun_file, CUSTOM_LUN_FILE, 0);
		if (TWFunc::Get_Root_Path(DataManager::GetCurrentStoragePath()) == "/data") {
			TWPartition* Mount = Find_Next_Storage("", true);
			if (Mount) {
				if (!Open_Lun_File(Mount->Mount_Point, lun_file)) {
					goto error_handle;
				}
			} else {
				gui_err("unable_locate_storage=Unable to locate storage device.");
				goto error_handle;
			}
		} else if (!Open_Lun_File(DataManager::GetCurrentStoragePath(), lun_file)) {
			goto error_handle;
		}
	} else {
		LOGINFO("Device has multiple lun files\n");
		TWPartition* Mount1;
		TWPartition* Mount2;
		sprintf(lun_file, CUSTOM_LUN_FILE, 0);
		Mount1 = Find_Next_Storage("", true);
		if (Mount1) {
			if (!Open_Lun_File(Mount1->Mount_Point, lun_file)) {
				goto error_handle;
			}
			sprintf(lun_file, CUSTOM_LUN_FILE, 1);
			Mount2 = Find_Next_Storage(Mount1->Mount_Point, true);
			if (Mount2 && Mount2->Mount_Point != Mount1->Mount_Point) {
				Open_Lun_File(Mount2->Mount_Point, lun_file);
			// Mimic single lun code: Mount CurrentStoragePath if it's not /data
			} else if (TWFunc::Get_Root_Path(DataManager::GetCurrentStoragePath()) != "/data") {
				Open_Lun_File(DataManager::GetCurrentStoragePath(), lun_file);
			}
		// Mimic single lun code: Mount CurrentStoragePath if it's not /data
		} else if (TWFunc::Get_Root_Path(DataManager::GetCurrentStoragePath()) != "/data" && !Open_Lun_File(DataManager::GetCurrentStoragePath(), lun_file)) {
			gui_err("unable_locate_storage=Unable to locate storage device.");
			goto error_handle;
		}
	}
	property_set("sys.storage.ums_enabled", "1");
	property_set("sys.usb.config", "mass_storage,adb");
	return true;
error_handle:
	if (mtp_was_enabled)
		if (!Enable_MTP())
			Disable_MTP();
	return false;
}

int TWPartitionManager::usb_storage_disable(void) {
	int index, ret = 0;
	char lun_file[255], ch[2] = {0, 0};
	string str = ch;

	for (index=0; index<2; index++) {
		sprintf(lun_file, CUSTOM_LUN_FILE, index);
		ret = TWFunc::write_to_file(lun_file, str);
		if (ret < 0) {
			break;
		}
	}
	Mount_All_Storage();
	Update_System_Details();
	UnMount_Main_Partitions();
	property_set("sys.storage.ums_enabled", "0");
	property_set("sys.usb.config", "adb");
	if (mtp_was_enabled)
		if (!Enable_MTP())
			Disable_MTP();
	if (ret < 0 && index == 0) {
		LOGERR("Unable to write to ums lunfile '%s'.", lun_file);
		return false;
	} else {
		return true;
	}
	return true;
}

void TWPartitionManager::Mount_All_Storage(void) {
	std::vector<TWPartition*>::iterator iter;

	for (iter = Partitions.begin(); iter != Partitions.end(); iter++) {
		if ((*iter)->Is_Storage)
			(*iter)->Mount(false);
	}
}

void TWPartitionManager::UnMount_Main_Partitions(void) {
	// Unmounts system and data if data is not data/media
	// Also unmounts boot if boot is mountable
	LOGINFO("Unmounting main partitions...\n");

	TWPartition *Partition = Find_Partition_By_Path ("/vendor");

	if (Partition != NULL) UnMount_By_Path("/vendor", false);
	UnMount_By_Path (Get_Android_Root_Path(), true);
	Partition = Find_Partition_By_Path ("/product");
	if (Partition != NULL) UnMount_By_Path("/product", false);
	if (!datamedia)
		UnMount_By_Path("/data", true);

	Partition = Find_Partition_By_Path ("/boot");
	if (Partition != NULL && Partition->Can_Be_Mounted)
		Partition->UnMount(true);
}

int TWPartitionManager::Partition_SDCard(void)
{
  char temp[255];
  string Storage_Path, Command, Device, fat_str, ext_str, start_loc, end_loc,
    ext_format, sd_path, tmpdevice;
  int ext, swap, total_size = 0, fat_size;

  gui_msg("start_partition_sd=Partitioning SD Card...");

  // Locate and validate device to partition
  TWPartition *SDCard =
    Find_Partition_By_Path(DataManager::GetCurrentPartPath());

  if (SDCard->Is_Adopted_Storage)
    SDCard->Revert_Adopted();

  if (SDCard == NULL || !SDCard->Removable || SDCard->Has_Data_Media)
    {
      gui_err("partition_sd_locate=Unable to locate device to partition.");
      return false;
    }

  // Unmount everything
  if (!SDCard->UnMount(true))
    return false;
  TWPartition *SDext = Find_Partition_By_Path("/sd-ext");
  if (SDext != NULL)
    {
      if (!SDext->UnMount(true))
	return false;
    }
  char *swappath = getenv("SWAPPATH");
  if (swappath != NULL)
    {
      LOGINFO("Unmounting swap at '%s'\n", swappath);
      umount(swappath);
    }

  // Determine block device
  if (SDCard->Alternate_Block_Device.empty())
    {
      SDCard->Find_Actual_Block_Device();
      Device = SDCard->Actual_Block_Device;
      // Just use the root block device
      Device.resize(strlen("/dev/block/mmcblkX"));
    }
  else
    {
      Device = SDCard->Alternate_Block_Device;
    }

  // Find the size of the block device:
  total_size =
    (int) (TWFunc::IOCTL_Get_Block_Size(Device.c_str()) / (1048576));

  DataManager::GetValue("tw_sdext_size", ext);
  DataManager::GetValue("tw_swap_size", swap);
  DataManager::GetValue("tw_sdpart_file_system", ext_format);
  fat_size = total_size - ext - swap;
  LOGINFO
    ("sd card mount point %s block device is '%s', sdcard size is: %iMB, fat size: %iMB, ext size: %iMB, ext system: '%s', swap size: %iMB\n",
     DataManager::GetCurrentPartPath().c_str(), Device.c_str(), total_size,
     fat_size, ext, ext_format.c_str(), swap);

  // Determine partition sizes
  if (swap == 0 && ext == 0)
    {
      fat_str = "-0";
    }
  else
    {
      memset(temp, 0, sizeof(temp));
      sprintf(temp, "%i", fat_size);
      fat_str = temp;
      fat_str += "MB";
    }
  if (swap == 0)
    {
      ext_str = "-0";
    }
  else
    {
      memset(temp, 0, sizeof(temp));
      sprintf(temp, "%i", ext);
      ext_str = "+";
      ext_str += temp;
      ext_str += "MB";
    }

  if (ext + swap > total_size)
    {
      gui_err("ext_swap_size=EXT + Swap size is larger than sdcard size.");
      return false;
    }

  gui_msg("remove_part_table=Removing partition table...");
  Command = "sgdisk --zap-all " + Device;
  LOGINFO("Command is: '%s'\n", Command.c_str());
  if (TWFunc::Exec_Cmd(Command) != 0)
    {
      gui_err("unable_rm_part=Unable to remove partition table.");
      Update_System_Details();
      return false;
    }
  gui_msg(Msg("create_part=Creating {1} partition...") ("FAT32"));
  Command =
    "sgdisk  --new=0:0:" + fat_str +
    " --change-name=0:\"Microsoft basic data\" --typecode=0:EBD0A0A2-B9E5-4433-87C0-68B6B72699C7 "
    + Device;
  LOGINFO("Command is: '%s'\n", Command.c_str());
  if (TWFunc::Exec_Cmd(Command) != 0)
    {
      gui_msg(Msg
	      (msg::kError,
	       "unable_to_create_part=Unable to create {1} partition.")
	      ("FAT32"));
      return false;
    }
  if (ext > 0)
    {
      gui_msg(Msg("create_part=Creating {1} partition...") ("EXT"));
      Command =
	"sgdisk --new=0:0:" + ext_str +
	" --change-name=0:\"Linux filesystem\" " + Device;
      LOGINFO("Command is: '%s'\n", Command.c_str());
      if (TWFunc::Exec_Cmd(Command) != 0)
	{
	  gui_msg(Msg
		  (msg::kError,
		   "unable_to_create_part=Unable to create {1} partition.")
		  ("EXT"));
	  Update_System_Details();
	  return false;
	}
    }
  if (swap > 0)
    {
      gui_msg(Msg("create_part=Creating {1} partition...") ("swap"));
      Command =
	"sgdisk --new=0:0:-0 --change-name=0:\"Linux swap\" --typecode=0:0657FD6D-A4AB-43C4-84E5-0933C84B4F4F "
	+ Device;
      LOGINFO("Command is: '%s'\n", Command.c_str());
      if (TWFunc::Exec_Cmd(Command) != 0)
	{
	  gui_msg(Msg
		  (msg::kError,
		   "unable_to_create_part=Unable to create {1} partition.")
		  ("swap"));
	  Update_System_Details();
	  return false;
	}
    }

  // Convert GPT to MBR
  Command = "sgdisk --gpttombr " + Device;
  if (TWFunc::Exec_Cmd(Command) != 0)
    LOGINFO("Failed to covert partition GPT to MBR\n");

  // Tell the kernel to rescan the partition table
  int fd = open(Device.c_str(), O_RDONLY);
  ioctl(fd, BLKRRPART, 0);
  close(fd);

  string format_device = Device;
  if (Device.substr(0, 17) == "/dev/block/mmcblk")
    format_device += "p";

  // Format new partitions to proper file system
  if (fat_size > 0)
    {
      Command = "mkfs.fat " + format_device + "1";
      TWFunc::Exec_Cmd(Command);
    }
  if (ext > 0)
    {
      if (SDext == NULL)
	{
	  Command =
	    "mke2fs -t " + ext_format + " -m 0 " + format_device + "2";
	  gui_msg(Msg("format_sdext_as=Formatting sd-ext as {1}...")
		  (ext_format));
	  LOGINFO("Formatting sd-ext after partitioning, command: '%s'\n",
		  Command.c_str());
	  TWFunc::Exec_Cmd(Command);
	}
      else
	{
	  SDext->Wipe(ext_format);
	}
    }
  if (swap > 0)
    {
      Command = "mkswap " + format_device;
      if (ext > 0)
	Command += "3";
      else
	Command += "2";
      TWFunc::Exec_Cmd(Command);
    }

  // recreate TWRP folder and rewrite settings - these will be gone after sdcard is partitioned
  if (SDCard->Mount(true))
    {
      string TWRP_Folder = SDCard->Mount_Point + "/Fox";
      mkdir(TWRP_Folder.c_str(), 0777);
      DataManager::Flush();
    }

  Update_System_Details();
  gui_msg("part_complete=Partitioning complete.");
  return true;
}

// Fox: single standard OTG path with extras for the rest.
//
// /usb_otg (flags entry -> /dev/block/otg-usb, a symlink the OTG daemon
// keeps on the current first USB partition) is THE standard ext-storage
// path: Mount, file manager and backup target it. vold still enumerates
// every partition as /auto0-N (needed: partitions 2..N have no other
// representation), so without suppression the first partition shows
// twice (/usb_otg + /auto0-1) and the unmountable /auto0 parent clutters
// every list. Suppression is by device identity, never by name:
// a subpartition is hidden only when its block device IS the otg-usb
// target (daemon dead / symlink missing -> old behavior, nothing hidden).
static std::string FoxNormalizeBlock(const std::string& dev) {
	std::string out;
	out.reserve(dev.size());
	for (size_t i = 0; i < dev.size(); i++) {
		if (dev[i] == '/' && !out.empty() && out[out.size() - 1] == '/')
			continue;
		out.push_back(dev[i]);
	}
	return out;
}

static std::string FoxOtgCoveredDevice(void) {
	char link[256];
	ssize_t n = readlink("/dev/block/otg-usb", link, sizeof(link) - 1);
	if (n <= 0)
		return "";
	link[n] = '\0';
	std::string target = link;
	if (!target.empty() && target[0] != '/')
		target = "/dev/block/" + target;
	return FoxNormalizeBlock(target);
}

static bool FoxIsUsbOtgDuplicate(bool isSub, const std::string& subOf,
				   const std::string& blkDevice) {
	if (!isSub || subOf != "/auto0")
		return false;
	std::string covered = FoxOtgCoveredDevice();
	if (covered.empty())
		return false;
	return FoxNormalizeBlock(blkDevice) == covered;
}

void TWPartitionManager::Get_Partition_List(string ListType,
					    std::vector < PartitionList >
					    *Partition_List)
{
  std::vector < TWPartition * >::iterator iter;
  // Fox: runtime dm truth interception — re-add TWRP objects for dm
  // devices mapped after startup before building any GUI list, so the
  // mount menu follows the live mapper state with no manual refresh.
  Fox_Rescan_Super_Volumes();
  // Fox: live scan for /auto0 USB volumes (hotplug volumes appear after
  // fstab write, so the write-once Has_SubPartition flag can't be trusted
  // here). Computed once, used by the mount/storage filters below.
  bool foxUsbHasVolumes = false;
  for (iter = Partitions.begin(); iter != Partitions.end(); iter++)
    {
      if ((*iter)->Is_SubPartition && (*iter)->SubPartition_Of == "/auto0")
	{
	  foxUsbHasVolumes = true;
	  break;
	}
    }
  if (ListType == "mount")
    {
      for (iter = Partitions.begin(); iter != Partitions.end(); iter++)
	{
	  if ((*iter)->Can_Be_Mounted)
	    {
	      // Fox: hide the voldmanaged USB placeholder (/auto0, Display
	      // "Storage") while no media is present — otherwise the mount
	      // menu shows a dead "Storage" entry that can only fail.
	      // Hotplug updates Is_Present via uevent, so a real stick
	      // reappears here by itself; the flags-based /usb_otg entry
	      // is untouched.
	      if (!(*iter)->Is_Present &&
	          (*iter)->Mount_Point.compare(0, 5, "/auto") == 0)
	        continue;
	      // Fox: the /auto0 parent is never mountable once partitions
	      // exist (a partitioned disk cannot mount as a whole) — its
	      // volumes carry the data. Hide it whenever volumes are known
	      // (live scan above); the no-partition (superfloppy) case
	      // still mounts the parent directly, so it stays visible then.
	      if ((*iter)->Mount_Point == "/auto0" && !(*iter)->Is_SubPartition
	          && foxUsbHasVolumes)
	        continue;
	      // Fox: hide the first USB volume (/auto0-1, ...) when it IS
	      // the /usb_otg device (same block node via the otg-usb
	      // symlink) — otherwise the standard path and the vold volume
	      // show the same partition twice. Volumes 2..N stay listed.
	      if (FoxIsUsbOtgDuplicate((*iter)->Is_SubPartition,
	                               (*iter)->SubPartition_Of,
	                               (*iter)->Primary_Block_Device))
	        continue;
	      struct PartitionList part;
	      part.Display_Name = (*iter)->Display_Name;
	      part.Mount_Point = (*iter)->Mount_Point;
	      part.selected = (*iter)->Is_Mounted();
	      Partition_List->push_back(part);
	    }
	}
    }
  else if (ListType == "part_option")
    {
      for (iter = Partitions.begin(); iter != Partitions.end(); iter++)
	{
	  if ((*iter)->Wipe_Available_in_GUI && !(*iter)->Is_SubPartition)
	    {
	      struct PartitionList part;
	      part.Display_Name = (*iter)->Display_Name;
	      part.Mount_Point = (*iter)->Mount_Point;
	      part.selected = 0;
	      Partition_List->push_back(part);
	    }
	}

    }
    else if (ListType == "storage")
    {
      char free_space[255];
      string Current_Storage = DataManager::GetCurrentStoragePath();
      for (iter = Partitions.begin(); iter != Partitions.end(); iter++)
	{
      if ((*iter)->Is_Storage)
	    {
	      // Fox: same OTG dedup as the mount list — the /auto0 parent
	      // (unmountable with partitions) and the first volume when it
	      // duplicates /usb_otg stay out of the storage selector; the
	      // flags-based /usb_otg entry itself is untouched.
	      if (!(*iter)->Is_Present &&
	          (*iter)->Storage_Path.compare(0, 5, "/auto") == 0)
	        continue;
	      if ((*iter)->Storage_Path == "/auto0" && !(*iter)->Is_SubPartition
	          && foxUsbHasVolumes)
	        continue;
	      if (FoxIsUsbOtgDuplicate((*iter)->Is_SubPartition,
	                               (*iter)->SubPartition_Of,
	                               (*iter)->Primary_Block_Device))
	        continue;
	      struct PartitionList part;
	      sprintf(free_space, "%llu", (*iter)->Free / 1024 / 1024);
	      part.Display_Name = (*iter)->Storage_Name + " (";
	      part.Display_Name += free_space;
		  part.Display_Name += gui_parse_text("{@mbyte}");
		  part.Display_Name += ")";
	      part.Mount_Point = (*iter)->Storage_Path;
	      if ((*iter)->Storage_Path == Current_Storage)
		part.selected = 1;
	      else
		part.selected = 0;
	      Partition_List->push_back(part);
	    }
	}
    }
  else if (ListType == "backup")
    {
      char backup_size[255];
      unsigned long long Backup_Size;
      for (iter = Partitions.begin(); iter != Partitions.end(); iter++)
	{
	  if (((*iter)->Can_Be_Backed_Up || (((*iter)->Can_Be_Adv_Backed_Up) && (DataManager::GetIntValue("fox_adv_backup") != 0 ))) && !(*iter)->Is_SubPartition
	      && (*iter)->Is_Present)
	    {
	      struct PartitionList part;
	      Backup_Size = (*iter)->Backup_Size;
	      if ((*iter)->Has_SubPartition)
		{
		  std::vector < TWPartition * >::iterator subpart;

					for (subpart = Partitions.begin(); subpart != Partitions.end(); subpart++) {
						if ((*subpart)->Is_SubPartition && ((*subpart)->Can_Be_Backed_Up || ((*subpart)->Can_Be_Adv_Backed_Up && DataManager::GetIntValue("fox_adv_backup") != 0 )) && (*subpart)->Is_Present && (*subpart)->SubPartition_Of == (*iter)->Mount_Point)
							Backup_Size += (*subpart)->Backup_Size;
					}
				}
				part.PartitionSize = Backup_Size;
				part.isFiles = (*iter)->Backup_Method == BM_FILES ? true : false;
				sprintf(backup_size, Backup_Size % 1048576 == 0 ? "%.0lf" : "%.2lf", (double)Backup_Size / 1048576);
				part.Display_Name = (*iter)->Backup_Display_Name + " (";
				part.Display_Name += backup_size;
				part.Display_Name += gui_parse_text("{@mbyte}");
				part.Display_Name += ")";
				part.Mount_Point = (*iter)->Backup_Path;
				part.selected = 0;
				Partition_List->push_back(part);
			}
		}
	} else if (ListType == "restore") {
		string Restore_List, restore_path;
		TWPartition* restore_part = NULL;

		DataManager::GetValue("tw_restore_list", Restore_List);
		if (!Restore_List.empty()) {
			size_t start_pos = 0, end_pos = Restore_List.find(";", start_pos);
			while (end_pos != string::npos && start_pos < Restore_List.size()) {
				restore_path = Restore_List.substr(start_pos, end_pos - start_pos);
				struct PartitionList part;
				if (restore_path.compare("ADB_Backup") == 0) {
					part.Display_Name = "ADB Backup";
					part.Mount_Point = "ADB Backup";
					part.selected = 1;
					Partition_List->push_back(part);
					break;
				}
				if ((restore_part = Find_Partition_By_Path(restore_path)) != NULL) {
					if ((restore_part->Backup_Name == "recovery" && !restore_part->Can_Be_Backed_Up) || restore_part->Is_SubPartition) {
						// Don't allow restore of recovery (causes problems on some devices)
						// Don't add subpartitions to the list of items
					} else {
						part.Display_Name = restore_part->Backup_Display_Name;
						part.Mount_Point = restore_part->Backup_Path;
						part.selected = 1;
						Partition_List->push_back(part);
					}
				} else {
					gui_msg(Msg(msg::kError, "restore_unable_locate=Unable to locate '{1}' partition for restoring.")(restore_path));
				}
				start_pos = end_pos + 1;
				end_pos = Restore_List.find(";", start_pos);
			}
		}
	} else if (ListType == "wipe") {
		struct PartitionList dalvik;
		dalvik.Display_Name = gui_parse_text("{@dalvik}");
		dalvik.Mount_Point = "DALVIK";
		dalvik.selected = 0;
		Partition_List->push_back(dalvik);
		for (iter = Partitions.begin(); iter != Partitions.end(); iter++) {
			if ((*iter)->Wipe_Available_in_GUI && !(*iter)->Is_SubPartition) {
				// Fox: same /auto0 rule as the mount list above — wiping
				// absent USB media is meaningless (guaranteed error), so
				// the phantom "Storage" stays out of the wipe menu too.
				// DALVIK / INTERNAL / flags-driven entries unaffected.
				if (!(*iter)->Is_Present &&
				    (*iter)->Mount_Point.compare(0, 5, "/auto") == 0)
					continue;
				struct PartitionList part;
				part.Display_Name = (*iter)->Display_Name;
				part.Mount_Point = (*iter)->Mount_Point;
				part.selected = 0;
				Partition_List->push_back(part);
			}
			if ((*iter)->Has_Android_Secure) {
				struct PartitionList part;
				part.Display_Name = (*iter)->Backup_Display_Name;
				part.Mount_Point = (*iter)->Backup_Path;
				part.selected = 0;
				Partition_List->push_back(part);
			}
			if ((*iter)->Has_Data_Media) {
				struct PartitionList datamedia;
				datamedia.Display_Name = (*iter)->Storage_Name;
				datamedia.Mount_Point = "INTERNAL";
				datamedia.selected = 0;
				Partition_List->push_back(datamedia);
			}
		}
	} else if (ListType == "flashimg") {
		for (iter = Partitions.begin(); iter != Partitions.end(); iter++) {
			if ((*iter)->Can_Flash_Img && (*iter)->Is_Present) {
				struct PartitionList part;
				part.Display_Name = (*iter)->Backup_Display_Name;
				part.Mount_Point = (*iter)->Backup_Path;
				part.selected = 0;
				Partition_List->push_back(part);
			}
		}

		if (DataManager::GetIntValue("tw_has_repack_tools") != 0 && DataManager::GetIntValue("tw_has_boot_slots") != 0 && DataManager::GetIntValue("tw_include_install_recovery_ramdisk") != 0) {
			std::string dest_partition = "/boot";
			#if defined(BOARD_MOVE_RECOVERY_RESOURCES_TO_VENDOR_BOOT) || defined(FOX_VENDOR_BOOT_RECOVERY)
				dest_partition = "/vendor_boot";
			#elif defined(OF_AB_DEVICE_WITH_RECOVERY_PARTITION)
				dest_partition = "/recovery";
			#endif

			TWPartition* boot = Find_Partition_By_Path(dest_partition);
			if (boot) {
				// Allow flashing kernels and ramdisks
				struct PartitionList repack_ramdisk;
				repack_ramdisk.Display_Name = gui_lookup("install_twrp_ramdisk", "Install Recovery Ramdisk");
				repack_ramdisk.Mount_Point = "/repack_ramdisk";
				repack_ramdisk.selected = 0;
				Partition_List->push_back(repack_ramdisk);
				LOGINFO("Install Recovery Ramdisk: target partition=%s\n", dest_partition.c_str());
				/*struct PartitionList repack_kernel; For now let's leave repacking kernels under advanced only
				repack_kernel.Display_Name = gui_lookup("install_kernel", "Install Kernel");
				repack_kernel.Mount_Point = "/repack_kernel";
				repack_kernel.selected = 0;
				Partition_List->push_back(repack_kernel);*/
			}
		}
	} else {
		LOGERR("Unknown list type '%s' requested for TWPartitionManager::Get_Partition_List\n", ListType.c_str());
	}
}

int TWPartitionManager::Fstab_Processed(void) {
  return Partitions.size();
}

void TWPartitionManager::Output_Storage_Fstab(void) {
	std::vector<TWPartition*>::iterator iter;
	char storage_partition[255];
	std::string Temp;
	std::string cacheDir = TWFunc::get_log_dir();

	if (cacheDir.empty()) {
		LOGINFO("Unable to find cache directory\n");
		return;
	}

	std::string storageFstab = TWFunc::get_log_dir() + "recovery/storage.fstab";
	FILE *fp = fopen(storageFstab.c_str(), "w");

	if (fp == NULL) {
		gui_msg(Msg(msg::kError, "unable_to_open=Unable to open '{1}'.")(storageFstab));
		return;
	}

	// Iterate through all partitions
	for (iter = Partitions.begin(); iter != Partitions.end(); iter++) {
		if ((*iter)->Is_Storage) {
			Temp = (*iter)->Storage_Path + ";" + (*iter)->Storage_Name + ";\n";
			strcpy(storage_partition, Temp.c_str());
			fwrite(storage_partition, sizeof(storage_partition[0]), strlen(storage_partition) / sizeof(storage_partition[0]), fp);
		}
	}
	fclose(fp);
}

TWPartition *TWPartitionManager::Get_Default_Storage_Partition()
{
	TWPartition *res = NULL;
	for (std::vector<TWPartition*>::iterator iter = Partitions.begin(); iter != Partitions.end(); ++iter) {
		if (!(*iter)->Is_Storage)
			continue;

		if ((*iter)->Is_Settings_Storage)
			return *iter;

		if (!res)
			res = *iter;
	}
	return res;
}

bool TWPartitionManager::Enable_MTP(void) {
#ifdef TW_HAS_MTP
	if (mtppid) {
		LOGINFO("MTP already enabled\n");
		return true;
	}

	int mtppipe[2];

	if (pipe(mtppipe) < 0) {
		LOGERR("Error creating MTP pipe\n");
		return false;
	}

	char old_value[PROPERTY_VALUE_MAX];
	property_get("sys.usb.config", old_value, "");
	if (strcmp(old_value, "mtp,adb") != 0) {
		char vendor[PROPERTY_VALUE_MAX];
		char product[PROPERTY_VALUE_MAX];
		property_set("sys.usb.config", "none");
		property_get("usb.vendor", vendor, "18D1");
		property_get("usb.product.mtpadb", product, "4EE2");
		string vendorstr = vendor;
		string productstr = product;
		TWFunc::write_to_file("/sys/class/android_usb/android0/idVendor", vendorstr);
		TWFunc::write_to_file("/sys/class/android_usb/android0/idProduct", productstr);
		property_set("sys.usb.config", "mtp,adb");
	}
	/* To enable MTP debug, use the twrp command line feature:
	 * twrp set tw_mtp_debug 1
	 */
	twrpMtp *mtp = new twrpMtp(DataManager::GetIntValue("tw_mtp_debug"));
	mtppid = mtp->forkserver(mtppipe);
	if (mtppid) {
		close(mtppipe[0]); // Host closes read side
		mtp_write_fd = mtppipe[1];
		DataManager::SetValue("tw_mtp_enabled", 1);
		Add_All_MTP_Storage();
		return true;
	} else {
		close(mtppipe[0]);
		close(mtppipe[1]);
		gui_err("mtp_fail=Failed to enable MTP");
		return false;
	}
#else
	gui_err("no_mtp=MTP support not included");
#endif
	DataManager::SetValue("tw_mtp_enabled", 0);
	return false;
}

void TWPartitionManager::Add_All_MTP_Storage(void) {
#ifdef TW_HAS_MTP
	std::vector<TWPartition*>::iterator iter;

	if (!mtppid)
		return; // MTP is not enabled

	for (iter = Partitions.begin(); iter != Partitions.end(); iter++) {
		if ((*iter)->Is_Storage && (*iter)->Is_Present && (*iter)->Mount(false))
			Add_Remove_MTP_Storage((*iter), MTP_MESSAGE_ADD_STORAGE);
	}
#else
	return;
#endif
}

bool TWPartitionManager::Disable_MTP(void) {
	char old_value[PROPERTY_VALUE_MAX];
	property_set("sys.usb.ffs.mtp.ready", "0");
	property_get("sys.usb.config", old_value, "");
	if (strcmp(old_value, "adb") != 0) {
		char vendor[PROPERTY_VALUE_MAX];
		char product[PROPERTY_VALUE_MAX];
		property_set("sys.usb.config", "none");
		property_get("usb.vendor", vendor, "18D1");
		property_get("usb.product.adb", product, "D001");
		string vendorstr = vendor;
		string productstr = product;
		TWFunc::write_to_file("/sys/class/android_usb/android0/idVendor", vendorstr);
		TWFunc::write_to_file("/sys/class/android_usb/android0/idProduct", productstr);
		usleep(2000);
	}
#ifdef TW_HAS_MTP
	if (mtppid) {
		LOGINFO("Disabling MTP\n");
		int status;
		kill(mtppid, SIGKILL);
		mtppid = 0;
		// We don't care about the exit value, but this prevents a zombie process
		waitpid(mtppid, &status, 0);
		close(mtp_write_fd);
		mtp_write_fd = -1;
	}
#endif
	property_set("sys.usb.config", "adb");
#ifdef TW_HAS_MTP
	DataManager::SetValue("tw_mtp_enabled", 0);
	return true;
#endif
	return false;
}

TWPartition* TWPartitionManager::Find_Partition_By_MTP_Storage_ID(unsigned int Storage_ID) {
	std::vector<TWPartition*>::iterator iter;

	for (iter = Partitions.begin(); iter != Partitions.end(); iter++) {
		if ((*iter)->MTP_Storage_ID == Storage_ID)
			return (*iter);
	}
	return NULL;
}

bool TWPartitionManager::Add_Remove_MTP_Storage(TWPartition* Part, int message_type) {
#ifdef TW_HAS_MTP
	struct mtpmsg mtp_message;

	if (!mtppid)
		return false; // MTP is disabled

	if (mtp_write_fd < 0) {
		LOGINFO("MTP: mtp_write_fd is not set\n");
		return false;
	}

	if (Part) {
		if (Part->MTP_Storage_ID == 0)
			return false;
		if (message_type == MTP_MESSAGE_REMOVE_STORAGE) {
			mtp_message.message_type = MTP_MESSAGE_REMOVE_STORAGE; // Remove
			LOGINFO("sending message to remove %i\n", Part->MTP_Storage_ID);
			mtp_message.storage_id = Part->MTP_Storage_ID;
			if (write(mtp_write_fd, &mtp_message, sizeof(mtp_message)) <= 0) {
				LOGINFO("error sending message to remove storage %i\n", Part->MTP_Storage_ID);
				return false;
			} else {
				LOGINFO("Message sent, remove storage ID: %i\n", Part->MTP_Storage_ID);
				return true;
			}
		} else if (message_type == MTP_MESSAGE_ADD_STORAGE && Part->Is_Mounted()) {
			mtp_message.message_type = MTP_MESSAGE_ADD_STORAGE; // Add
			mtp_message.storage_id = Part->MTP_Storage_ID;
			string path = Part->Storage_Path;
			if ((TWFunc::Get_Root_Path(Fox_Home) == Part->Mount_Point) && !Part->Symlink_Path.empty())
				path = Part->Symlink_Path;
			if (path.size() >= sizeof(mtp_message.path)) {
				LOGERR("Storage path '%s' too large for mtpmsg\n", path.c_str());
				return false;
			}
			strcpy(mtp_message.path, path.c_str());
			if (Part->Storage_Name.size() >= sizeof(mtp_message.display)) {
				LOGERR("Storage name '%s' too large for mtpmsg\n", Part->Storage_Name.c_str());
				return false;
			}
			strcpy(mtp_message.display, Part->Storage_Name.c_str());
			mtp_message.maxFileSize = Part->Get_Max_FileSize();
			LOGINFO("sending message to add %i '%s' '%s'\n", mtp_message.storage_id, mtp_message.path, mtp_message.display);
			if (write(mtp_write_fd, &mtp_message, sizeof(mtp_message)) <= 0) {
				LOGINFO("error sending message to add storage %i\n", Part->MTP_Storage_ID);
				return false;
			} else {
				LOGINFO("Message sent, add storage ID: %i '%s'\n", Part->MTP_Storage_ID, mtp_message.path);
				return true;
			}
		} else {
			LOGERR("Unknown MTP message type: %i\n", message_type);
		}
	} else {
		// This hopefully never happens as the error handling should
		// occur in the calling function.
		LOGINFO("TWPartitionManager::Add_Remove_MTP_Storage NULL partition given\n");
	}
	return true;
#else
	gui_err("no_mtp=MTP support not included");
	DataManager::SetValue("tw_mtp_enabled", 0);
	return false;
#endif
}

bool TWPartitionManager::Add_MTP_Storage(string Mount_Point) {
#ifdef TW_HAS_MTP
	TWPartition* Part = PartitionManager.Find_Partition_By_Path(Mount_Point);
	if (Part) {
		return PartitionManager.Add_Remove_MTP_Storage(Part, MTP_MESSAGE_ADD_STORAGE);
	} else {
		LOGINFO("TWFunc::Add_MTP_Storage unable to locate partition for '%s'\n", Mount_Point.c_str());
	}
#endif
	return false;
}

bool TWPartitionManager::Add_MTP_Storage(unsigned int Storage_ID) {
#ifdef TW_HAS_MTP
	TWPartition* Part = PartitionManager.Find_Partition_By_MTP_Storage_ID(Storage_ID);
	if (Part) {
		return PartitionManager.Add_Remove_MTP_Storage(Part, MTP_MESSAGE_ADD_STORAGE);
	} else {
		LOGINFO("TWFunc::Add_MTP_Storage unable to locate partition for %i\n", Storage_ID);
	}
#endif
	return false;
}

bool TWPartitionManager::Remove_MTP_Storage(string Mount_Point) {
#ifdef TW_HAS_MTP
	TWPartition* Part = PartitionManager.Find_Partition_By_Path(Mount_Point);
	if (Part) {
		return PartitionManager.Add_Remove_MTP_Storage(Part, MTP_MESSAGE_REMOVE_STORAGE);
	} else {
		LOGINFO("TWFunc::Remove_MTP_Storage unable to locate partition for '%s'\n", Mount_Point.c_str());
	}
#endif
	return false;
}

bool TWPartitionManager::Remove_MTP_Storage(unsigned int Storage_ID) {
#ifdef TW_HAS_MTP
	TWPartition* Part = PartitionManager.Find_Partition_By_MTP_Storage_ID(Storage_ID);
	if (Part) {
		return PartitionManager.Add_Remove_MTP_Storage(Part, MTP_MESSAGE_REMOVE_STORAGE);
	} else {
		LOGINFO("TWFunc::Remove_MTP_Storage unable to locate partition for %i\n", Storage_ID);
	}
#endif
	return false;
}

bool TWPartitionManager::Flash_Image(string& path, string& filename) {
	twrpRepacker repacker;
	int partition_count = 0;
	TWPartition* flash_part = NULL;
	string Flash_List, flash_path, full_filename;
	size_t start_pos = 0, end_pos = 0;

	full_filename = path + "/" + filename;

	gui_msg("image_flash_start=[IMAGE FLASH STARTED]");
	gui_msg(Msg("img_to_flash=Image to flash: '{1}'")(full_filename));

	if (!TWFunc::Path_Exists(full_filename)) {
		if (!Mount_By_Path(full_filename, true)) {
			return false;
		}
		if (!TWFunc::Path_Exists(full_filename)) {
			gui_msg(Msg(msg::kError, "unable_to_locate=Unable to locate {1}.")(full_filename));
			return false;
		}
	}

	DataManager::GetValue("tw_flash_partition", Flash_List);
	Repack_Type repack = REPLACE_NONE;
	if (Flash_List == "/repack_ramdisk;") {
		repack = REPLACE_RAMDISK;
	} else if (Flash_List == "/repack_kernel;") {
		repack = REPLACE_KERNEL;
	}
	if (repack != REPLACE_NONE) {
		Repack_Options_struct Repack_Options;
		Repack_Options.Type = repack;
		Repack_Options.Disable_Verity = false;
		Repack_Options.Disable_Force_Encrypt = false;
		Repack_Options.Backup_First = DataManager::GetIntValue("tw_repack_backup_first") != 0;
		return repacker.Repack_Image_And_Flash(full_filename, Repack_Options);
	}
	PartitionSettings part_settings;
	part_settings.Backup_Folder = path;
	unsigned long long total_bytes = TWFunc::Get_File_Size(full_filename);
	ProgressTracking progress(total_bytes);
	part_settings.progress = &progress;
	part_settings.adbbackup = false;
	part_settings.PM_Method = PM_RESTORE;
	gui_msg("calc_restore=Calculating restore details...");
	if (!Flash_List.empty()) {
		end_pos = Flash_List.find(";", start_pos);
		while (end_pos != string::npos && start_pos < Flash_List.size()) {
			flash_path = Flash_List.substr(start_pos, end_pos - start_pos);
			flash_part = Find_Partition_By_Path(flash_path);
			if (flash_part != NULL) {
				partition_count++;
				if (partition_count > 1) {
					gui_err("too_many_flash=Too many partitions selected for flashing.");
					return false;
				}
			} else {
				gui_msg(Msg(msg::kError, "flash_unable_locate=Unable to locate '{1}' partition for flashing.")(flash_path));
				return false;
			}
			start_pos = end_pos + 1;
			end_pos = Flash_List.find(";", start_pos);
		}
	}

	if (partition_count == 0) {
		gui_err("no_part_flash=No partitions selected for flashing.");
		return false;
	}

	DataManager::SetProgress(0.0);
	if (flash_part) {
		flash_part->Backup_FileName = filename;
		if (!flash_part->Flash_Image(&part_settings))
			return false;
	} else {
		gui_err("invalid_flash=Invalid flash partition specified.");
		return false;
	}
	gui_highlight("flash_done=IMAGE FLASH COMPLETED]");
	return true;
}

void TWPartitionManager::Translate_Partition(const char* path, const char* resource_name, const char* default_value) {
	TWPartition* part = PartitionManager.Find_Partition_By_Path(path);
	if (part) {
		if (part->Is_Adopted_Storage) {
			part->Display_Name = part->Display_Name + " - " + gui_lookup("data", "Data");
			part->Backup_Display_Name = part->Display_Name;
			part->Storage_Name = part->Storage_Name + " - " + gui_lookup("adopted_storage", "Adopted Storage");
		} else {
			part->Display_Name = gui_lookup(resource_name, default_value);
			part->Backup_Display_Name = part->Display_Name;
		}
	}
}

void TWPartitionManager::Translate_Partition(const char* path, const char* resource_name, const char* default_value, const char* storage_resource_name, const char* storage_default_value) {
	TWPartition* part = PartitionManager.Find_Partition_By_Path(path);
	if (part) {
		if (part->Is_Adopted_Storage) {
			part->Backup_Display_Name = part->Display_Name + " - " + gui_lookup("data_backup", "Data (excl. storage)");
			part->Display_Name = part->Display_Name + " - " + gui_lookup("data", "Data");
			part->Storage_Name = part->Storage_Name + " - " + gui_lookup("adopted_storage", "Adopted Storage");
		} else {
			part->Display_Name = gui_lookup(resource_name, default_value);
			part->Backup_Display_Name = part->Display_Name;
			if (part->Is_Storage)
				part->Storage_Name = gui_lookup(storage_resource_name, storage_default_value);
		}
	}
}

void TWPartitionManager::Translate_Partition(const char* path, const char* resource_name, const char* default_value, const char* storage_resource_name, const char* storage_default_value, const char* backup_name, const char* backup_default) {
	TWPartition* part = PartitionManager.Find_Partition_By_Path(path);
	if (part) {
		if (part->Is_Adopted_Storage) {
			part->Backup_Display_Name = part->Display_Name + " - " + gui_lookup(backup_name, backup_default);
			part->Display_Name = part->Display_Name + " - " + gui_lookup("data", "Data");
			part->Storage_Name = part->Storage_Name + " - " + gui_lookup("adopted_storage", "Adopted Storage");
		} else {
			part->Display_Name = gui_lookup(resource_name, default_value);
			part->Backup_Display_Name = gui_lookup(backup_name, backup_default);
			if (part->Is_Storage)
				part->Storage_Name = gui_lookup(storage_resource_name, storage_default_value);
		}
	}
}

void TWPartitionManager::Translate_Partition_Display_Names() {
	LOGINFO("Translating partition display names\n");
	Translate_Partition("/system", "system", "System");
	Translate_Partition("/system_image", "system_image", "System Image");
	Translate_Partition("/vendor", "vendor", "Vendor");
	Translate_Partition("/vendor_image", "vendor_image", "Vendor Image");
	Translate_Partition("/cache", "cache", "Cache");
	Translate_Partition("/boot", "boot", "Boot");
	Translate_Partition("/recovery", "recovery", "Recovery");
	if (!datamedia) {
		Translate_Partition("/data", "data", "Data", "internal", "Internal Storage");
		Translate_Partition("/sdcard", "sdcard", "SDCard", "sdcard", "SDCard");
		Translate_Partition("/internal_sd", "sdcard", "SDCard", "sdcard", "SDCard");
		Translate_Partition("/internal_sdcard", "sdcard", "SDCard", "sdcard", "SDCard");
		Translate_Partition("/emmc", "sdcard", "SDCard", "sdcard", "SDCard");
	} else {
		Translate_Partition("/data", "data", "Data", "internal", "Internal Storage", "data_backup", "Data (excl. storage)");
	}
	Translate_Partition("/external_sd", "microsd", "Micro SDCard", "microsd", "Micro SDCard", "data_backup", "Data (excl. storage)");
	Translate_Partition("/external_sdcard", "microsd", "Micro SDCard", "microsd", "Micro SDCard", "data_backup", "Data (excl. storage)");
	Translate_Partition("/sdcard1", "microsd", "Micro SDCard", "microsd", "Micro SDCard", "data_backup", "Data (excl. storage)");
	Translate_Partition("/usb_otg", "usb_storage", "USB-Storage", "usb_storage", "USB-Storage");
	Translate_Partition("/storage", "internal", "Internal Storage");
	Translate_Partition("/sd-ext", "sdext", "SD-EXT");

	// Android secure is a special case
	TWPartition* part = PartitionManager.Find_Partition_By_Path("/and-sec");
	if (part)
		part->Backup_Display_Name = gui_lookup("android_secure", "Android Secure");

	std::vector<TWPartition*>::iterator sysfs;
	for (sysfs = Partitions.begin(); sysfs != Partitions.end(); sysfs++) {
		if (!(*sysfs)->Sysfs_Entry.empty()) {
			Translate_Partition((*sysfs)->Mount_Point.c_str(), "autostorage", "Storage", "autostorage", "Storage");
		}
	}

	// This updates the text on all of the storage selection buttons in the GUI
	DataManager::SetBackupFolder();
}

bool TWPartitionManager::Decrypt_Adopted()
{
#ifdef TW_INCLUDE_CRYPTO

  int SDK = TWFunc::Get_Android_SDK_Version();
  #if defined(OF_SKIP_DECRYPTED_ADOPTED_STORAGE)
    if (SDK > 30) {
  	   LOGINFO("Decrypt_Adopted: skipping adopted storage decryption on Android 12+\n");
  	   return false;
     }
  #endif

  bool ret = false;
  if (!Mount_By_Path("/data", false))
    {
      LOGERR("Cannot decrypt adopted storage because /data will not mount\n");
      return false;
    }

  string path = "/data/system/storage.xml";
  if (SDK > 30 && TWFunc::Path_Exists(path)) {
      	if(!TWFunc::Check_Xml_Format(path)) {
         	string oldpath = path;
         	if (TWFunc::abx_to_xml(path, path)) {
         		LOGINFO("Android 12+: '%s' has been converted into plain text xml (%s).\n", oldpath.c_str(), path.c_str());
         	}
         	else {
         		LOGINFO("Android 12+: '%s' is binary. Skipping adopted storage decryption.\n", path.c_str());
         		return false;
         	}
      	}
      	else
      		LOGINFO("Android 12+: '%s' is not in binary format. Proceeding...\n", path.c_str());
  }

  DataManager::SetValue("tw_settings_path", Fox_Home);
  LOGINFO("Decrypt adopted storage starting\n");
  char *xmlFile =
    PageManager::LoadFileToBuffer(path, NULL);
  xml_document <> *doc = NULL;
  xml_node <> *volumes = NULL;
  string Primary_Storage_UUID = "";
  if (xmlFile != NULL)
    {
      LOGINFO("successfully loaded %s\n", path.c_str());
      doc = new xml_document <> ();
      doc->parse < 0 > (xmlFile);
      volumes = doc->first_node("volumes");
      if (volumes)
	{
	  xml_attribute <> *psuuid =
	    volumes->first_attribute("primaryStorageUuid");
	  if (psuuid)
	    {
	      Primary_Storage_UUID = psuuid->value();
	    }
	}
    }
  else
    {
      LOGINFO("No %s for adopted storage\n", path.c_str());
      return false;
    }
  std::vector < TWPartition * >::iterator adopt;
  for (adopt = Partitions.begin(); adopt != Partitions.end(); adopt++)
    {

	if ((*adopt)->Removable && !(*adopt)->Is_Present && (*adopt)->Adopted_Mount_Delay > 0) {
			// On some devices, the external mmc driver takes some time
			// to recognize the card, in which case the "actual block device"
			// would not have been found yet. We wait the specified delay
			// and then try again.
			LOGINFO("Sleeping %d seconds for adopted storage.\n", (*adopt)->Adopted_Mount_Delay);
			sleep((*adopt)->Adopted_Mount_Delay);
			(*adopt)->Find_Actual_Block_Device();
	}

      if ((*adopt)->Removable && (*adopt)->Is_Present)
	{
	  if ((*adopt)->Decrypt_Adopted() == 0)
	    {
	      ret = true;
	      if (volumes)
		{
		  xml_node <> *volume = volumes->first_node("volume");
		  while (volume)
		    {
		      xml_attribute <> *guid =
			volume->first_attribute("partGuid");
		      if (guid)
			{
			  string GUID = (*adopt)->Adopted_GUID.c_str();
			  GUID.insert(8, "-");
			  GUID.insert(13, "-");
			  GUID.insert(18, "-");
			  GUID.insert(23, "-");

			  if (strcasecmp(GUID.c_str(), guid->value()) == 0)
			    {
			      xml_attribute <> *attr =
				volume->first_attribute("nickname");
			      if (attr && attr->value()
				  && strlen(attr->value()) > 0)
				{
				  (*adopt)->Storage_Name = attr->value();
				  (*adopt)->Display_Name =
				    (*adopt)->Storage_Name;
				  (*adopt)->Backup_Display_Name =
				    (*adopt)->Storage_Name;
				  LOGINFO
				    ("storage name from storage.xml is '%s'\n",
				     attr->value());
				}
			      attr = volume->first_attribute("fsUuid");
			      if (attr && !Primary_Storage_UUID.empty()
				  && strcmp(Primary_Storage_UUID.c_str(),
					    attr->value()) == 0)
				{
				  TWPartition *Dat =
				    Find_Partition_By_Path("/data");
				  if (Dat)
				    {
				      LOGINFO
					("Internal storage is found on adopted storage '%s'\n",
					 (*adopt)->Display_Name.c_str());
				      LOGINFO
					("Changing '%s' to point to '%s'\n",
					 Dat->Symlink_Mount_Point.c_str(),
					 (*adopt)->Storage_Path.c_str());
				      (*adopt)->Symlink_Mount_Point =
					Dat->Symlink_Mount_Point;
				      Dat->Symlink_Mount_Point = "";
				      // Toggle mounts to ensure that the symlink mount point (probably /sdcard) is mounted to the right location
				      Dat->UnMount(false);
				      Dat->Mount(false);
				      (*adopt)->UnMount(false);
				      (*adopt)->Mount(false);
				    }
				}
			      break;
			    }
			}
		      volume = volume->next_sibling("volume");
		    }
		}
	      Update_System_Details();
	      Output_Partition((*adopt));
	    }
	}
    }
  if (xmlFile)
    {
      doc->clear();
      delete doc;
      free(xmlFile);
    }
  return ret;
#else
  LOGINFO("Decrypt_Adopted: no crypto support\n");
  return false;
#endif
}

void TWPartitionManager::Remove_Partition_By_Path(string Path) {
	std::vector<TWPartition*>::iterator iter;
	string Local_Path = TWFunc::Get_Root_Path(Path);

	for (iter = Partitions.begin(); iter != Partitions.end(); iter++) {
		if ((*iter)->Mount_Point == Local_Path || (!(*iter)->Symlink_Mount_Point.empty() && (*iter)->Symlink_Mount_Point == Local_Path)) {
			LOGINFO("Found and erasing '%s' from partition list\n", Local_Path.c_str());
			Partitions.erase(iter);
			return;
		}
	}
}

void TWPartitionManager::Override_Active_Slot(const string& Slot) {
	LOGINFO("Overriding slot to '%s'\n", Slot.c_str());
	Active_Slot_Display = Slot;
	DataManager::SetValue("tw_active_slot", Slot);
	PartitionManager.Update_System_Details();
}

void TWPartitionManager::Set_Active_Slot(const string& Slot) {
	if (Slot != "A" && Slot != "B") {
		LOGERR("Set_Active_Slot invalid slot '%s'\n", Slot.c_str());
		return;
	}
	if (Active_Slot_Display == Slot)
		return;
	LOGINFO("Setting active slot %s\n", Slot.c_str());
#ifdef AB_OTA_UPDATER
	if (!Active_Slot_Display.empty()) {
		const auto module = BootControlClient::WaitForService();
		if (module == nullptr) {
			LOGERR("Error getting bootctrl module.\n");
		} else {
			int32_t slot_number = 0;
			if (Slot == "B")
				slot_number = 1;
			CommandResult result = module->SetActiveBootSlot(slot_number);
			if (!result.success)
				gui_msg(Msg(msg::kError, "unable_set_boot_slot=Error changing bootloader boot slot to {1}")(Slot));
		}
		DataManager::SetValue("tw_active_slot", Slot); // Doing this outside of this if block may result in a seg fault because the DataManager may not be ready yet
	}
#else
	LOGERR("Boot slot feature not present\n");
#endif
	Active_Slot_Display = Slot;
	if (Fstab_Processed())
		Update_System_Details();
}

string TWPartitionManager::Get_Booted_Slot_Suffix() {
	// Physical booted slot. Order matters: the /tmp snapshot (written
	// once at startup, before any spoof) is the ONLY unspoofable
	// source. bootctl get-current-slot reads the spoofable cmdline /
	// props on this stack (proven live: it flips with no reboot), so it
	// is only a fallback for sessions predating the snapshot.
	// Fail-closed: "" means "unknown, refuse".
	{
		FILE* bf = fopen("/tmp/fox_booted_slot", "r");
		if (bf) {
			char b = (char)fgetc(bf);
			fclose(bf);
			if (b == 'A')
				return "_a";
			if (b == 'B')
				return "_b";
		}
	}
	FILE* p = popen("/system/bin/bootctl get-current-slot 2>/dev/null", "r");
	if (!p)
		return "";
	char buf[16] = {0};
	bool ok = (fgets(buf, sizeof(buf), p) != nullptr);
	pclose(p);
	if (!ok)
		return "";
	string s(buf);
	size_t end = s.find_last_not_of(" \t\r\n");
	if (end == string::npos)
		return "";
	s.erase(end + 1);
	if (s == "0")
		return "_a";
	if (s == "1")
		return "_b";
	return "";
}

string TWPartitionManager::Get_Booted_Slot_Display() {
	string s = Get_Booted_Slot_Suffix();
	if (s == "_a")
		return "A";
	if (s == "_b")
		return "B";
	return "";
}

string TWPartitionManager::Get_Bootctrl_Active_Slot() {
	// Fresh bootctrl read, bypassing the cached Display. External
	// runtime switchers (DFE NEO-style zips, manual bootctl) move the
	// active slot behind TWRP's back; installers reconcile against this.
	FILE* p = popen("/system/bin/bootctl get-active-boot-slot 2>/dev/null", "r");
	if (!p)
		return "";
	char buf[16] = {0};
	bool ok = (fgets(buf, sizeof(buf), p) != nullptr);
	pclose(p);
	if (!ok)
		return "";
	string s(buf);
	size_t end = s.find_last_not_of(" \t\r\n");
	if (end == string::npos)
		return "";
	s.erase(end + 1);
	if (s == "0")
		return "A";
	if (s == "1")
		return "B";
	return "";
}

// Forward declaration (defined further below next to Unmap_Super_Devices).
static bool DestroyLogicalPartition_Retry(const std::string& name);

// Spoof one slot-token file (/proc/cmdline, /proc/bootconfig) with a bind
// mount. Edits always start from the pristine copy saved on the first
// spoof, so switching back and forth never stacks edits.
static bool Spoof_Slot_File(const string& path, const string& new_suffix) {
	const char* slash = strrchr(path.c_str(), '/');
	const string name = slash ? slash + 1 : path;
	const string stage = "/tmp/fox_slotspoof";
	mkdir(stage.c_str(), 0755);
	const string orig = stage + "/orig_" + name;
	const string edited = stage + "/new_" + name;
	struct stat st;
	string content;
	if (stat(orig.c_str(), &st) == 0) {
		FILE* f = fopen(orig.c_str(), "r");
		if (!f)
			return false;
		char buf[8192];
		size_t n = fread(buf, 1, sizeof(buf) - 1, f);
		fclose(f);
		buf[n] = '\0';
		content = buf;
	} else {
		FILE* f = fopen(path.c_str(), "r");
		if (!f) {
			LOGINFO("Live_Switch_Slot: no %s, skipping spoof\n", path.c_str());
			return true;
		}
		char buf[8192];
		size_t n = fread(buf, 1, sizeof(buf) - 1, f);
		fclose(f);
		buf[n] = '\0';
		content = buf;
		FILE* o = fopen(orig.c_str(), "w");
		if (!o)
			return false;
		fwrite(content.c_str(), 1, content.size(), o);
		fclose(o);
	}
	static const char* pres[] = {
		"androidboot.slot_suffix=",
		"androidboot.slot=",
		"androidboot.slot_suffix = \"",
	};
	bool found = false;
	for (size_t t = 0; t < sizeof(pres) / sizeof(pres[0]); t++) {
		string pre(pres[t]);
		size_t pos = 0;
		while ((pos = content.find(pre, pos)) != string::npos) {
			size_t v = pos + pre.size();
			if (content.compare(v, 2, "_a") == 0 || content.compare(v, 2, "_b") == 0) {
				found = true;
				if (content.compare(v, 2, new_suffix) != 0)
					content.replace(v, 2, new_suffix);
				pos = v + 2;
				continue;
			}
			pos = v;
		}
	}
	if (!found) {
		LOGINFO("Live_Switch_Slot: no slot tokens in %s, skipping spoof\n", path.c_str());
		return true;
	}
	LOGINFO("Live_Switch_Slot: spoofing %s to %s\n", path.c_str(), new_suffix.c_str());
	FILE* o = fopen(edited.c_str(), "w");
	if (!o)
		return false;
	fwrite(content.c_str(), 1, content.size(), o);
	fclose(o);
	if (mount(edited.c_str(), path.c_str(), nullptr, MS_BIND, nullptr) != 0) {
		LOGERR("Live_Switch_Slot: bind mount %s failed: %s\n", path.c_str(), strerror(errno));
		return false;
	}
	LOGINFO("Live_Switch_Slot: spoofed %s to %s\n", path.c_str(), new_suffix.c_str());
	return true;
}

bool TWPartitionManager::Live_Switch_Slot(const string& Slot) {
	if (Slot != "A" && Slot != "B") {
		LOGERR("Live_Switch_Slot invalid slot '%s'\n", Slot.c_str());
		return false;
	}
	string old_suffix = Get_Active_Slot_Suffix();
	string new_suffix = (Slot == "A") ? "_a" : "_b";
	LOGINFO("Live_Switch_Slot %s (session was %s)\n", Slot.c_str(), Active_Slot_Display.c_str());

	Set_Active_Slot(Slot);
	if (Get_Active_Slot_Display() != Slot) {
		LOGERR("Live_Switch_Slot: display verify failed\n");
		return false;
	}

	// Mounts taken down below, to remount after the new slot is mapped.
	std::vector<string> unmounted_here;

	{
		FILE* f = fopen("/proc/mounts", "r");
		if (f) {
			char line[1024];
			std::vector<string> mnts;
			while (fgets(line, sizeof(line), f)) {
				char src[512], mnt[512];
				if (sscanf(line, "%511s %511s", src, mnt) != 2)
					continue;
				string s(src), m(mnt);
				bool is_mapper = (s.compare(0, 19, "/dev/block/mapper/") == 0);
				bool is_dm = is_mapper || (s.compare(0, 8, "/dev/dm-") == 0)
					|| (s.compare(0, 14, "/dev/block/dm-") == 0);
				if (!is_dm || m.empty() || m == "/")
					continue;
				auto starts_with = [](const string& v, const char* p) {
					return v.compare(0, strlen(p), p) == 0;
				};
				if (m == "/tmp" || m == "/data" || m == "/sdcard" || m == "/persist" || m == "/cache"
					|| starts_with(m, "/persist/") || starts_with(m, "/data/") || starts_with(m, "/sdcard/")
					|| starts_with(m, "/usb-otg") || starts_with(m, "/external_sd") || starts_with(m, "/efs")
					|| starts_with(m, "/dev/") || starts_with(m, "/proc/") || starts_with(m, "/sys/"))
					continue;
				{
					size_t slash = s.find_last_of('/');
					string sbase = (slash == string::npos) ? s : s.substr(slash + 1);
					if (sbase == "userdata" || sbase == "zoned_device"
						|| sbase.compare(0, 12, "userdata_exp") == 0)
						continue;
				}
				if (is_mapper) {
					size_t slash = s.find_last_of('/');
					string base = (slash == string::npos) ? s : s.substr(slash + 1);
					if (base.size() >= 2 && base.compare(base.size() - 2, 2, new_suffix) == 0)
						continue;
				}
				mnts.push_back(m);
			}
			fclose(f);
			sort(mnts.begin(), mnts.end(), [](const string& a, const string& b) { return a.size() > b.size(); });
			mnts.erase(unique(mnts.begin(), mnts.end()), mnts.end());
			for (size_t i = 0; i < mnts.size(); i++) {
				if (umount(mnts[i].c_str()) == 0 || umount2(mnts[i].c_str(), MNT_DETACH) == 0) {
					LOGINFO("Live_Switch_Slot: unmounted %s\n", mnts[i].c_str());
					unmounted_here.push_back(mnts[i]);
				} else
					LOGINFO("Live_Switch_Slot: keep %s (busy, harmless)\n", mnts[i].c_str());
			}
		}
	}

	{
		DIR* d = opendir("/dev/block/mapper");
		if (d) {
			struct dirent* de;
			while ((de = readdir(d)) != NULL) {
				string n(de->d_name);
				if (n == "." || n == ".." || n == "by-uuid")
					continue;
				if (n == "userdata" || n.compare(0, 12, "userdata_exp") == 0 || n == "zoned_device")
					continue;
				if (n.size() >= 2 && n.compare(n.size() - 2, 2, new_suffix) == 0)
					continue;
				string full = string("/dev/block/mapper/") + n;
				char link[PATH_MAX];
				ssize_t len = readlink(full.c_str(), link, sizeof(link) - 1);
				if (len > 0) {
					link[len] = '\0';
					string tgt(link);
					size_t slash = tgt.find_last_of('/');
					string base = (slash == string::npos) ? tgt : tgt.substr(slash + 1);
					if (base.compare(0, 3, "dm-") != 0) {
						LOGINFO("Live_Switch_Slot: skip alias %s\n", n.c_str());
						continue;
					}
				}
				if (DestroyLogicalPartition_Retry(n))
					LOGINFO("Live_Switch_Slot: unmapped stale %s\n", n.c_str());
				else
					LOGINFO("Live_Switch_Slot: keep %s (busy or foreign, harmless)\n", n.c_str());
			}
			closedir(d);
		}
	}

	{
		string cmd = string("/sbin/resetprop ro.boot.slot_suffix ") + new_suffix + " >/dev/null 2>&1";
		int rc = system(cmd.c_str());
		if (rc != 0) {
			cmd = string("/system/bin/resetprop ro.boot.slot_suffix ") + new_suffix + " >/dev/null 2>&1";
			rc = system(cmd.c_str());
			if (rc != 0)
				LOGERR("Live_Switch_Slot: resetprop missing/failed, props stay booted truth\n");
		}
		if (rc == 0)
			LOGINFO("Live_Switch_Slot: spoofed ro.boot.slot_suffix=%s\n", new_suffix.c_str());
		Spoof_Slot_File("/proc/cmdline", new_suffix);
		Spoof_Slot_File("/proc/bootconfig", new_suffix);
	}

	if (android::base::GetBoolProperty("ro.virtual_ab.enabled", false)) {
		Unlock_Block_Partitions();
	}
	// Map the new slot's volumes via siw (the designated LP channel):
	// Mount_By_Path would trigger FoxRescan first, which drops objects
	// whose dm nodes do not exist yet — before mount can materialize
	// them (field case: empty mapper + "Unable to find partition").
	// siw maps dm nodes directly without touching TWRP objects; the
	// details refresh below then resolves sizes. Best-effort per volume.
	{
		const char* siw_bin = access("/system/bin/siw", X_OK) == 0
			? "/system/bin/siw" : "siw";
		for (std::vector<TWPartition*>::iterator it = Partitions.begin();
				it != Partitions.end(); ++it) {
			if (!(*it)->Is_Super)
				continue;
			string bare = Get_Bare_Partition_Name((*it)->Get_Mount_Point());
			string full = bare + new_suffix;
			string cmd = string(siw_bin) + " map --partition " + full
				+ " --force-writable /dev/block/by-name/super 2>&1";
			FILE* sp = popen(cmd.c_str(), "r");
			string out;
			if (sp) {
				char buf[256];
				while (fgets(buf, sizeof(buf), sp))
					out += buf;
				int rc = pclose(sp);
				if (rc == 0 || out.find("already mapped") != string::npos)
					LOGINFO("Live_Switch_Slot: mapped %s\n", full.c_str());
				else
					LOGINFO("Live_Switch_Slot: map %s failed (%s)\n",
						full.c_str(), out.c_str());
			} else {
				LOGINFO("Live_Switch_Slot: cannot run siw for %s\n", full.c_str());
			}
		}
	}
	// Restore the pre-switch mounts (now resolving to the new slot).
	for (size_t i = 0; i < unmounted_here.size(); i++) {
		if (PartitionManager.Mount_By_Path(unmounted_here[i], false))
			LOGINFO("Live_Switch_Slot: remounted %s\n", unmounted_here[i].c_str());
		else
			LOGINFO("Live_Switch_Slot: keep %s unmounted (harmless)\n", unmounted_here[i].c_str());
	}
	Update_System_Details();
	LOGINFO("Live_Switch_Slot %s done\n", Slot.c_str());
	return true;
}

string TWPartitionManager::Get_Internal_Storage_Path() {
   std::string s = getenv("EXTERNAL_STORAGE");
   if (s == "") 
        s = "/sdcard";
  return s;
}

string TWPartitionManager::Get_Active_Slot_Suffix() {
	if (Active_Slot_Display == "A")
		return "_a";
	return "_b";
}
string TWPartitionManager::Get_Active_Slot_Display() {
	return Active_Slot_Display;
}

string TWPartitionManager::Get_Android_Root_Path() {
	return "/system_root";
}

void TWPartitionManager::Remove_Uevent_Devices(const string& Mount_Point) {
	std::vector<TWPartition*>::iterator iter;

	for (iter = Partitions.begin(); iter != Partitions.end(); ) {
		if ((*iter)->Is_SubPartition && (*iter)->SubPartition_Of == Mount_Point) {
			TWPartition *part = *iter;
			LOGINFO("%s was removed by uevent data\n", (*iter)->Mount_Point.c_str());
			(*iter)->UnMount(false);
			rmdir((*iter)->Mount_Point.c_str());
			iter = Partitions.erase(iter);
			delete part;
		} else {
			iter++;
		}
	}
}

void TWPartitionManager::Handle_Uevent(const Uevent_Block_Data& uevent_data) {
	std::vector<TWPartition*>::iterator iter;

	for (iter = Partitions.begin(); iter != Partitions.end(); iter++) {
		if (!(*iter)->Sysfs_Entry.empty()) {
			string device;
			size_t wildcard = (*iter)->Sysfs_Entry.find("*");
			if (wildcard != string::npos) {
				device = (*iter)->Sysfs_Entry.substr(0, wildcard);
			} else {
				device = (*iter)->Sysfs_Entry;
			}
			if (device == uevent_data.sysfs_path.substr(0, device.size())) {
				// Found a match
				if (uevent_data.action == "add") {
					(*iter)->Primary_Block_Device = "/dev/block/" + uevent_data.block_device;
					(*iter)->Alternate_Block_Device = (*iter)->Primary_Block_Device;
					(*iter)->Is_Present = true;
					LOGINFO("Found a match '%s' '%s'\n", uevent_data.block_device.c_str(), device.c_str());
					if (!Decrypt_Adopted()) {
						LOGINFO("No adopted storage so finding actual block device\n");
						(*iter)->Find_Actual_Block_Device();
					}
					return;
				} else if (uevent_data.action == "remove") {
					(*iter)->Is_Present = false;
					(*iter)->Primary_Block_Device = "";
					(*iter)->Actual_Block_Device = "";
					Remove_Uevent_Devices((*iter)->Mount_Point);
					return;
				}
			}
		}
	}

	if (!PartitionManager.Get_Super_Status())
		LOGINFO("Found no matching fstab entry for uevent device '%s' - %s\n", uevent_data.sysfs_path.c_str(), uevent_data.action.c_str());
}

void TWPartitionManager::setup_uevent() {
	struct sockaddr_nl nls;

	if (uevent_pfd.fd >= 0) {
		LOGINFO("uevent already set up\n");
		return;
	}

	// Open hotplug event netlink socket
	memset(&nls,0,sizeof(struct sockaddr_nl));
	nls.nl_family = AF_NETLINK;
	nls.nl_pid = getpid();
	nls.nl_groups = -1;
	uevent_pfd.events = POLLIN;
	uevent_pfd.fd = socket(PF_NETLINK, SOCK_DGRAM, NETLINK_KOBJECT_UEVENT);
	if (uevent_pfd.fd==-1) {
		LOGERR("uevent not root\n");
		return;
	}

	// Listen to netlink socket
	if (::bind(uevent_pfd.fd, (struct sockaddr *) &nls, sizeof(struct sockaddr_nl)) < 0) {
		LOGERR("Bind failed\n");
		return;
	}
	set_select_fd();
	Coldboot();
}

Uevent_Block_Data TWPartitionManager::get_event_block_values(char *buf, int len) {
	Uevent_Block_Data ret;
	ret.subsystem = "";
	char *ptr = buf;
	const char *end = buf + len;

	buf[len - 1] = '\0';
	while (ptr < end) {
		if (strncmp(ptr, "ACTION=", strlen("ACTION=")) == 0) {
			ptr += strlen("ACTION=");
			ret.action = ptr;
		} else if (strncmp(ptr, "SUBSYSTEM=", strlen("SUBSYSTEM=")) == 0) {
			ptr += strlen("SUBSYSTEM=");
			ret.subsystem = ptr;
		} else if (strncmp(ptr, "DEVTYPE=", strlen("DEVTYPE=")) == 0) {
			ptr += strlen("DEVTYPE=");
			ret.type = ptr;
		} else if (strncmp(ptr, "DEVPATH=", strlen("DEVPATH=")) == 0) {
			ptr += strlen("DEVPATH=");
			ret.sysfs_path += ptr;
		} else if (strncmp(ptr, "DEVNAME=", strlen("DEVNAME=")) == 0) {
			ptr += strlen("DEVNAME=");
			ret.block_device += ptr;
		} else if (strncmp(ptr, "MAJOR=", strlen("MAJOR=")) == 0) {
			ptr += strlen("MAJOR=");
			ret.major = atoi(ptr);
		} else if (strncmp(ptr, "MINOR=", strlen("MINOR=")) == 0) {
			ptr += strlen("MINOR=");
			ret.minor = atoi(ptr);
		}
		ptr += strlen(ptr) + 1;
	}
	return ret;
}

void TWPartitionManager::read_uevent() {
	char buf[1024];

	int len = recv(uevent_pfd.fd, buf, sizeof(buf), MSG_DONTWAIT);
	if (len == -1) {
      		// remove this message (already noted as TWRP issue #1294)
		// LOGINFO("recv error on uevent\n");
		return;
	}
	/*int i = 0; // Print all uevent output for test /debug
	while (i<len) {
		printf("%s\n", buf+i);
		i += strlen(buf+i)+1;
	}*/
	Uevent_Block_Data uevent_data = get_event_block_values(buf, len);
	if (uevent_data.subsystem == "block" && uevent_data.type == "disk") {
		PartitionManager.Handle_Uevent(uevent_data);
	}
}

void TWPartitionManager::close_uevent() {
	if (uevent_pfd.fd > 0)
		close(uevent_pfd.fd);
	uevent_pfd.fd = -1;
}

void TWPartitionManager::Add_Partition(TWPartition* Part) {
	Partitions.push_back(Part);
}

void TWPartitionManager::Coldboot_Scan(std::vector<string> *sysfs_entries, const string& Path, int depth) {
	string Real_Path = Path;
	char real_path[PATH_MAX];
	if (realpath(Path.c_str(), &real_path[0])) {
		string Real_Path = real_path;
		std::vector<string>::iterator iter;
		for (iter = sysfs_entries->begin(); iter != sysfs_entries->end(); iter++) {
			if (Real_Path.find((*iter)) != string::npos) {
				string Write_Path = Real_Path + "/uevent";
				if (TWFunc::Path_Exists(Write_Path)) {
					const char* write_val = "add\n";
					TWFunc::write_to_file(Write_Path, write_val);
					break;
				}
			}
		}
	}

	DIR* d = opendir(Path.c_str());
	if (d != NULL) {
		struct dirent* de;
		while ((de = readdir(d)) != NULL) {
			if (de->d_name[0] == '.' || (de->d_type != DT_DIR && depth > 0))
				continue;
			if (strlen(de->d_name) >= 4 && (strncmp(de->d_name, "ram", 3) == 0 || strncmp(de->d_name, "loop", 4) == 0))
				continue;

			string item = Path + "/";
			item.append(de->d_name);
			Coldboot_Scan(sysfs_entries, item, depth + 1);
		}
		closedir(d);
	}
}

void TWPartitionManager::Coldboot() {
	std::vector<TWPartition*>::iterator iter;
	std::vector<string> sysfs_entries;

	for (iter = Partitions.begin(); iter != Partitions.end(); iter++) {
		if (!(*iter)->Sysfs_Entry.empty()) {
			size_t wildcard_pos = (*iter)->Sysfs_Entry.find("*");
			if (wildcard_pos == string::npos)
				wildcard_pos = (*iter)->Sysfs_Entry.size();
			sysfs_entries.push_back((*iter)->Sysfs_Entry.substr(0, wildcard_pos));
		}
	}

	if (sysfs_entries.size() > 0)
		Coldboot_Scan(&sysfs_entries, "/sys/block", 0);
}

int TWPartitionManager::Run_OTA_Survival_Backup(bool adbbackup)
{
#ifdef FOX_VANILLA_BUILD
   LOGINFO("- OrangeFox: DEBUG: skipping the OTA_BAK process...\n");
   return 0;
#endif

  PartitionSettings part_settings;
  int partition_count = 0, disable_free_space_check = 0, skip_digest = 1;
  int gui_adb_backup;
  string Backup_Name, backup_path, Backup_List, theSystem;
  unsigned long long total_bytes = 0, free_space = 0;
  TWPartition *storage = NULL;
  struct tm *t;
  time_t seconds, total_start;
  size_t start_pos = 0, end_pos = 0;
  stop_backup.set_value(0);
  seconds = time(0);
  t = localtime(&seconds);

  part_settings.img_bytes_remaining = 0;
  part_settings.file_bytes_remaining = 0;
  part_settings.img_time = 0;
  part_settings.file_time = 0;
  part_settings.img_bytes = 0;
  part_settings.file_bytes = 0;
  part_settings.PM_Method = PM_BACKUP;
  bool DoSystemOnOTA = (DataManager::GetIntValue(FOX_DO_SYSTEM_ON_OTA) != 0);

  TWPartition *orangefox = Get_Default_Storage_Partition();
  if (orangefox)
    DataManager::SetValue("tw_storage_path", orangefox->Storage_Path);
  else
    DataManager::SetValue("tw_storage_path", "/");

  DataManager::GetValue("tw_enable_adb_backup", gui_adb_backup);
  if (gui_adb_backup == true)
    adbbackup = true;

  part_settings.adbbackup = adbbackup;
  time(&total_start);

  Update_System_Details_OTA_Survival();

  if (!Mount_Current_Storage(true))
    return false;


  if (skip_digest == 0)
    part_settings.generate_digest = true;
  else
    part_settings.generate_digest = false;

  DataManager::GetValue(FOX_SURVIVAL_FOLDER_VAR, part_settings.Backup_Folder);
  DataManager::GetValue(FOX_SURVIVAL_BACKUP_NAME, Backup_Name);

  part_settings.Backup_Folder =
    part_settings.Backup_Folder + "/" + Backup_Name;

  if (TWFunc::Has_Dynamic_Partitions()) 
  	theSystem = "/super";
  else
  	theSystem = "/system_image";
    
  TWPartition *sys_image = PartitionManager.Find_Partition_By_Path(theSystem);

  if (TWFunc::Has_Dynamic_Partitions()) 
  {
  	#ifdef OF_INCREMENTAL_OTA_BACKUP_SUPER
  	if (DoSystemOnOTA && sys_image != NULL)
       		Backup_List += theSystem + ";" + "/boot;";
  	else
       		Backup_List += "/boot;";
	#else
       		Backup_List += "/boot;";
	#endif
  } 
  else 
  {
  	#ifdef OF_NO_MIUI_OTA_VENDOR_BACKUP
    	// (old Xiaomi devices) - we are not going to backup vendor_image/vendor
  	#else
  	TWPartition *vend_image = PartitionManager.Find_Partition_By_Path("/vendor_image");
     	if (vend_image != NULL)
        	Backup_List += "/vendor_image;";
     	else
        	Backup_List += "/vendor;";
  	#endif

  	if (DoSystemOnOTA && sys_image != NULL)
       		Backup_List += theSystem + ";" + "/boot;";
  	else if (DoSystemOnOTA)
       		Backup_List += "/system;/boot;";
  	else
       		Backup_List += "/boot;";
  }

  if (!Backup_List.empty())
    {
      end_pos = Backup_List.find(";", start_pos);
      while (end_pos != string::npos && start_pos < Backup_List.size())
	{
	  backup_path = Backup_List.substr(start_pos, end_pos - start_pos);
	  part_settings.Part = Find_Partition_By_Path(backup_path);
	  if (part_settings.Part != NULL)
	    {
	      partition_count++;
	      if (part_settings.Part->Backup_Method == BM_FILES)
		part_settings.file_bytes += part_settings.Part->Backup_Size;
	      else
		part_settings.img_bytes += part_settings.Part->Backup_Size;
	      if (part_settings.Part->Has_SubPartition)
		{
		  std::vector < TWPartition * >::iterator subpart;

		  for (subpart = Partitions.begin();
		       subpart != Partitions.end(); subpart++)
		    {
		      if ((*subpart)->Can_Be_Backed_Up
			  && (*subpart)->Is_Present
			  && (*subpart)->Is_SubPartition
			  && (*subpart)->SubPartition_Of ==
			  part_settings.Part->Mount_Point)
			{
			  partition_count++;
			  if ((*subpart)->Backup_Method == BM_FILES)
			    part_settings.file_bytes +=
			      (*subpart)->Backup_Size;
			  else
			    part_settings.img_bytes +=
			      (*subpart)->Backup_Size;
			}
		    }
		}
	    }
	  else
	    {
	      gui_msg(Msg
		      (msg::kError,
		       "unable_to_locate_partition=Unable to locate '{1}' partition for backup calculations.")
		      (backup_path));
	    }
	  start_pos = end_pos + 1;
	  end_pos = Backup_List.find(";", start_pos);
	}
    }

  if (partition_count == 0)
    {
      gui_msg("no_partition_selected=No partitions selected for backup.");
      return false;
    }
  if (adbbackup)
    {
      if (twadbbu::Write_ADB_Stream_Header(partition_count) == false)
	{
	  return false;
	}
    }
  total_bytes = part_settings.file_bytes + part_settings.img_bytes;
  ProgressTracking progress(total_bytes);
  part_settings.progress = &progress;

  storage = Find_Partition_By_Path(DataManager::GetCurrentStoragePath());
  if (storage != NULL)
    {
      free_space = storage->Free;
    }
  else
    {
      gui_err("unable_locate_storage=Unable to locate storage device.");
      return false;
    }

  if (adbbackup)
    disable_free_space_check = true;

  if (DoSystemOnOTA)
    {
      if (!disable_free_space_check)
	{
	  if (free_space - (1500 * 1024 * 1024) < total_bytes)
	    {
	      gui_err
		("fox_no_space_ota_survival=Not enough free space on internal storage for creating the OTA survival.");
	      return false;
	    }
	}
    }
  else
    {
      if (!disable_free_space_check)
	{
	  if (free_space - (100 * 1024 * 1024) < total_bytes)
	    {
	      gui_err
		("fox_no_space_ota_survival=Not enough free space on internal storage for creating the OTA survival.");
	      return false;
	    }
	}
    }
  part_settings.img_bytes_remaining = part_settings.img_bytes;
  part_settings.file_bytes_remaining = part_settings.file_bytes;


  if (!TWFunc::Recursive_Mkdir(part_settings.Backup_Folder))
    {
      gui_err("fail_backup_folder=Failed to make backup folder.");
      return false;
    }

  DataManager::SetProgress(0.0);

  start_pos = 0;
  end_pos = Backup_List.find(";", start_pos);
  while (end_pos != string::npos && start_pos < Backup_List.size())
    {
      if (stop_backup.get_value() != 0)
	return -1;
      backup_path = Backup_List.substr(start_pos, end_pos - start_pos);
      part_settings.Part = Find_Partition_By_Path(backup_path);
      if (part_settings.Part != NULL)
	{
	  if (!Backup_Partition(&part_settings))
	    return false;
	}
      else
	{
	  gui_msg(Msg
		  (msg::kError,
		   "unable_to_locate_partition=Unable to locate '{1}' partition for backup calculations.")
		  (backup_path));
	}
      start_pos = end_pos + 1;
      end_pos = Backup_List.find(";", start_pos);
    }

  // Average BPS
  if (part_settings.img_time == 0)
    part_settings.img_time = 1;
  if (part_settings.file_time == 0)
    part_settings.file_time = 1;
  int img_bps = (int) part_settings.img_bytes / (int) part_settings.img_time;
  unsigned long long file_bps =
    part_settings.file_bytes / (int) part_settings.file_time;

  uint64_t actual_backup_size;
  if (!adbbackup)
    {
      TWExclude twe;
      actual_backup_size = twe.Get_Folder_Size(part_settings.Backup_Folder);
    }
  else
    actual_backup_size = part_settings.file_bytes + part_settings.img_bytes;
  actual_backup_size /= (1024LLU * 1024LLU);

  int prev_img_bps = 0, use_compression = 0;
  unsigned long long prev_file_bps = 0;
  DataManager::GetValue(TW_BACKUP_AVG_IMG_RATE, prev_img_bps);
  img_bps += (prev_img_bps * 4);
  img_bps /= 5;

  DataManager::GetValue(TW_USE_COMPRESSION_VAR, use_compression);
  if (use_compression)
    DataManager::GetValue(TW_BACKUP_AVG_FILE_COMP_RATE, prev_file_bps);
  else
    DataManager::GetValue(TW_BACKUP_AVG_FILE_RATE, prev_file_bps);
  file_bps += (prev_file_bps * 4);
  file_bps /= 5;

  DataManager::SetValue(TW_BACKUP_AVG_IMG_RATE, img_bps);
  if (use_compression)
    DataManager::SetValue(TW_BACKUP_AVG_FILE_COMP_RATE, file_bps);
  else
    DataManager::SetValue(TW_BACKUP_AVG_FILE_RATE, file_bps);

  Update_System_Details_OTA_Survival();
  UnMount_Main_Partitions();
  if (part_settings.adbbackup)
    {
      if (twadbbu::Write_ADB_Stream_Trailer() == false)
	{
	  return false;
	}
    }
  part_settings.adbbackup = false;
  DataManager::SetValue("tw_enable_adb_backup", 0);

  return true;
}

bool TWPartitionManager::Flash_Repacked_Image(string & path,
					      string & filename,
					      bool recovery)
{
  int partition_count = 0;
  TWPartition *flash_part = NULL;
  string Flash_List;
  if (!recovery)
    Flash_List = "/recovery;";
  else
    Flash_List = "/boot;";
  string flash_path, full_filename;
  size_t start_pos = 0, end_pos = 0;

  full_filename = path + "/" + filename;

  if (!TWFunc::Path_Exists(full_filename))
    {
      if (!Mount_By_Path(full_filename, true))
	{
	  return false;
	}
      if (!TWFunc::Path_Exists(full_filename))
	{
	  return false;
	}
    }

  PartitionSettings part_settings;
  part_settings.Backup_Folder = path;
  unsigned long long total_bytes = TWFunc::Get_File_Size(full_filename);
  ProgressTracking progress(total_bytes);
  part_settings.progress = &progress;
  part_settings.adbbackup = false;
  part_settings.PM_Method = PM_RESTORE;

  if (!Flash_List.empty())
    {
      end_pos = Flash_List.find(";", start_pos);
      while (end_pos != string::npos && start_pos < Flash_List.size())
	{
	  flash_path = Flash_List.substr(start_pos, end_pos - start_pos);
	  flash_part = Find_Partition_By_Path(flash_path);
	  if (flash_part != NULL)
	    {
	      partition_count++;
	      if (partition_count > 1)
		{
		  gui_err
		    ("too_many_flash=Too many partitions selected for flashing.");
		  return false;
		}
	    }
	  else
	    {
	      gui_msg(Msg
		      (msg::kError,
		       "flash_unable_locate=Unable to locate '{1}' partition for flashing.")
		      (flash_path));
	      return false;
	    }
	  start_pos = end_pos + 1;
	  end_pos = Flash_List.find(";", start_pos);
	}
    }

  if (partition_count == 0)
    {
      gui_err("no_part_flash=No partitions selected for flashing.");
      return false;
    }

  if (flash_part)
    {
      flash_part->Backup_FileName = filename;
      if (!flash_part->Flash_Image(&part_settings))
	return false;
    }
  else
    {
      gui_err("invalid_flash=Invalid flash partition specified.");
      return false;
    }
  return true;
}

int TWPartitionManager::Run_OTA_Survival_Restore(const string & Restore_Name)
{
#ifdef FOX_VANILLA_BUILD
   LOGINFO("- OrangeFox: DEBUG: skipping the OTA_RES process...\n");
   return 0;
#endif
  PartitionSettings part_settings;
  int check_digest = 0;

  time_t rStart, rStop;
  time(&rStart);
  string Restore_List, restore_path;
  size_t start_pos = 0, end_pos;

  part_settings.Backup_Folder = Restore_Name;
  part_settings.Part = NULL;
  part_settings.partition_count = 0;
  part_settings.total_restore_size = 0;
  part_settings.adbbackup = false;
  part_settings.PM_Method = PM_RESTORE;

  TWPartition *orangefox = Get_Default_Storage_Partition();
  if (orangefox)
    DataManager::SetValue("tw_storage_path", orangefox->Storage_Path);
  else
    DataManager::SetValue("tw_storage_path", "/");

  DataManager::GetValue("tw_restore_list", Restore_List);

  if (!Mount_Current_Storage(true))
    return false;

  // unlock partitions before MIUI OTA restore
  Unlock_Block_Partitions();
  //
  if (!Restore_List.empty())
    {
      end_pos = Restore_List.find(";", start_pos);
      while (end_pos != string::npos && start_pos < Restore_List.size())
	{
	  restore_path = Restore_List.substr(start_pos, end_pos - start_pos);
	  part_settings.Part = Find_Partition_By_Path(restore_path);
	  if (part_settings.Part != NULL)
	    {
	      if (part_settings.Part->Mount_Read_Only)
		return false;

	      string Full_Filename =
		part_settings.Backup_Folder + "/" +
		part_settings.Part->Backup_FileName;

	      if (check_digest > 0
		  && !twrpDigestDriver::Check_Digest(Full_Filename))
		return false;
	      part_settings.partition_count++;
	      part_settings.total_restore_size +=
		part_settings.Part->Get_Restore_Size(&part_settings);
	      if (part_settings.Part->Has_SubPartition)
		{
		  TWPartition *parentPart = part_settings.Part;
		  std::vector < TWPartition * >::iterator subpart;

		  for (subpart = Partitions.begin();
		       subpart != Partitions.end(); subpart++)
		    {
		      part_settings.Part = *subpart;
		      if ((*subpart)->Is_SubPartition
			  && (*subpart)->SubPartition_Of ==
			  parentPart->Mount_Point)
			{
			  if (check_digest > 0
			      && !twrpDigestDriver::
			      Check_Digest(Full_Filename))
			    return false;
			  part_settings.total_restore_size +=
			    (*subpart)->Get_Restore_Size(&part_settings);
			}
		    }
		}
	    }
	  else
	    {
	      gui_msg(Msg
		      (msg::kError,
		       "restore_unable_locate=Unable to locate '{1}' partition for restoring.")
		      (restore_path));
	    }
	  start_pos = end_pos + 1;
	  end_pos = Restore_List.find(";", start_pos);
	}
    }

  if (part_settings.partition_count == 0)
    {
      gui_err("no_part_restore=No partitions selected for restore.");
      return false;
    }

  DataManager::SetProgress(0.0);
  ProgressTracking progress(part_settings.total_restore_size);
  part_settings.progress = &progress;

  start_pos = 0;
  if (!Restore_List.empty())
    {
      end_pos = Restore_List.find(";", start_pos);
      while (end_pos != string::npos && start_pos < Restore_List.size())
	{
	  restore_path = Restore_List.substr(start_pos, end_pos - start_pos);

	  part_settings.Part = Find_Partition_By_Path(restore_path);
	  if (part_settings.Part != NULL)
	    {
	      part_settings.partition_count++;
	      if (!Restore_Partition(&part_settings))
		return false;
	    }
	  else
	    {
	      gui_msg(Msg
		      (msg::kError,
		       "restore_unable_locate=Unable to locate '{1}' partition for restoring.")
		      (restore_path));
	    }
	  start_pos = end_pos + 1;
	  end_pos = Restore_List.find(";", start_pos);
	}
    }
  UnMount_By_Path(Get_Android_Root_Path(), false);
  Update_System_Details_OTA_Survival();
  UnMount_Main_Partitions();
  time(&rStop);
  DataManager::SetValue("tw_file_progress", "");

  return true;
}


void TWPartitionManager::Update_System_Details_OTA_Survival(void)
{
  std::vector < TWPartition * >::iterator iter;
  int data_size = 0;
  #ifdef OF_REPORT_HARMLESS_MOUNT_ISSUES
  bool reporter = true;
  #else
  bool reporter = false;
  #endif

  for (iter = Partitions.begin(); iter != Partitions.end(); iter++)
    {
      (*iter)->Update_Size(reporter);
      if ((*iter)->Can_Be_Mounted)
	{
	  if ((*iter)->Mount_Point == Get_Android_Root_Path())
	    {
	      int backup_display_size =
		(int) ((*iter)->Backup_Size / 1048576LLU);
	      DataManager::SetValue(TW_BACKUP_SYSTEM_SIZE,
				    backup_display_size);
	    }
	  else if ((*iter)->Mount_Point == "/data"
		   || (*iter)->Mount_Point == "/datadata")
	    {
	      data_size += (int) ((*iter)->Backup_Size / 1048576LLU);
	    }
	  else if ((*iter)->Mount_Point == "/cache")
	    {
	      int backup_display_size =
		(int) ((*iter)->Backup_Size / 1048576LLU);
	      DataManager::SetValue(TW_BACKUP_CACHE_SIZE,
				    backup_display_size);
	    }
	  else if ((*iter)->Mount_Point == "/sd-ext")
	    {
	      int backup_display_size =
		(int) ((*iter)->Backup_Size / 1048576LLU);
	      DataManager::SetValue(TW_BACKUP_SDEXT_SIZE,
				    backup_display_size);
	      if ((*iter)->Backup_Size == 0)
		{
		  DataManager::SetValue(TW_HAS_SDEXT_PARTITION, 0);
		  DataManager::SetValue(TW_BACKUP_SDEXT_VAR, 0);
		}
	      else
		DataManager::SetValue(TW_HAS_SDEXT_PARTITION, 1);
	    }
	  else if ((*iter)->Has_Android_Secure)
	    {
	      int backup_display_size =
		(int) ((*iter)->Backup_Size / 1048576LLU);
	      DataManager::SetValue(TW_BACKUP_ANDSEC_SIZE,
				    backup_display_size);
	      if ((*iter)->Backup_Size == 0)
		{
		  DataManager::SetValue(TW_HAS_ANDROID_SECURE, 0);
		  DataManager::SetValue(TW_BACKUP_ANDSEC_VAR, 0);
		}
	      else
		DataManager::SetValue(TW_HAS_ANDROID_SECURE, 1);
	    }
	  else if ((*iter)->Mount_Point == "/boot")
	    {
	      int backup_display_size =
		(int) ((*iter)->Backup_Size / 1048576LLU);
	      DataManager::SetValue(TW_BACKUP_BOOT_SIZE, backup_display_size);
	      if ((*iter)->Backup_Size == 0)
		{
		  DataManager::SetValue("tw_has_boot_partition", 0);
		  DataManager::SetValue(TW_BACKUP_BOOT_VAR, 0);
		}
	      else
		DataManager::SetValue("tw_has_boot_partition", 1);
	    }
	}
      else
	{
	  // Handle unmountable partitions in case we reset defaults
	  if ((*iter)->Mount_Point == "/boot")
	    {
	      int backup_display_size =
		(int) ((*iter)->Backup_Size / 1048576LLU);
	      DataManager::SetValue(TW_BACKUP_BOOT_SIZE, backup_display_size);
	      if ((*iter)->Backup_Size == 0)
		{
		  DataManager::SetValue(TW_HAS_BOOT_PARTITION, 0);
		  DataManager::SetValue(TW_BACKUP_BOOT_VAR, 0);
		}
	      else
		DataManager::SetValue(TW_HAS_BOOT_PARTITION, 1);
	    }
	  else if ((*iter)->Mount_Point == "/recovery")
	    {
	      int backup_display_size =
		(int) ((*iter)->Backup_Size / 1048576LLU);
	      DataManager::SetValue(TW_BACKUP_RECOVERY_SIZE,
				    backup_display_size);
	      if ((*iter)->Backup_Size == 0)
		{
		  DataManager::SetValue(TW_HAS_RECOVERY_PARTITION, 0);
		  DataManager::SetValue(TW_BACKUP_RECOVERY_VAR, 0);
		}
	      else
		DataManager::SetValue(TW_HAS_RECOVERY_PARTITION, 1);
	    }
	  else if ((*iter)->Mount_Point == "/data")
	    {
	      data_size += (int) ((*iter)->Backup_Size / 1048576LLU);
	    }
	}
    }
  DataManager::SetValue(TW_BACKUP_DATA_SIZE, data_size);
  string current_storage_path = DataManager::GetCurrentStoragePath();
  TWPartition *FreeStorage = Find_Partition_By_Path(current_storage_path);
  if (FreeStorage != NULL)
    {
      // Attempt to mount storage
      if (!FreeStorage->Mount(false))
	{
	  gui_msg(Msg
		  (msg::kError,
		   "unable_to_mount_storage=Unable to mount storage"));
	  DataManager::SetValue(TW_STORAGE_FREE_SIZE, 0);
	}
      else
	{
	  DataManager::SetValue(TW_STORAGE_FREE_SIZE,
				(int) (FreeStorage->Free / 1048576LLU));
	}
    }
  else
    {
      LOGINFO("Unable to find storage partition '%s'.\n",
	      current_storage_path.c_str());
    }
  if (!Write_Fstab())
    LOGERR("Error creating fstab\n");
  return;
}

bool TWPartitionManager::Storage_Is_Encrypted(void)
{
  // FBE only
  if (TWFunc::Path_Exists("/data/unencrypted/key/version") || DataManager::GetIntValue(TW_IS_FBE) == 1)
 	return true;

  // Generic
  if (DataManager::GetIntValue(FOX_ENCRYPTED_DEVICE) == 1)
 	return true;

  if (DataManager::GetIntValue(TW_IS_ENCRYPTED) == 1 && DataManager::GetIntValue(TW_IS_DECRYPTED) == 1)
	return false;

  // FDE
  string res = "";
  string cmd = "cat /proc/mounts | grep /data | grep dm-";
  TWFunc::Exec_Cmd(cmd, res);
  //gui_print("RESULT of command:\n|%s|\n is |%s|\n", cmd.c_str(), res.c_str());
  if (res.empty())
     return false;
  else
     return true;
/*
  TWPartition *Part = Find_Partition_By_Path("/data");
  return (Part && Part->Is_Encrypted && !Part->Is_Decrypted);
*/
}

bool TWPartitionManager::Prepare_Empty_Folder(const std::string& Folder) {
	if (TWFunc::Path_Exists(Folder))
		TWFunc::removeDir(Folder, false);
	return TWFunc::Recursive_Mkdir(Folder);
}

#ifdef TW_HAS_MTP
bool TWPartitionManager::is_MTP_Enabled(void) {
  if (mtppid)
     return true;
  else
     return false;
}
#endif

std::string TWPartitionManager::Get_Bare_Partition_Name(std::string Mount_Point) {
	if (Mount_Point == "/system_root")
		return "system";
	else
		return TWFunc::Remove_Beginning_Slash(Mount_Point);
}

bool TWPartitionManager::Prepare_Super_Volume(TWPartition* twrpPart) {
    Fstab fstab;
	std::string bare_partition_name = Get_Bare_Partition_Name(twrpPart->Get_Mount_Point());

	// Fox: Prepare_Super_Volume now also runs on refresh paths
	// (Update_System_Details, Get_Partition_List, Mount_By_Path), not just
	// at startup — don't accumulate the display list unboundedly.
	if (std::find(Super_Partition_List.begin(), Super_Partition_List.end(),
			bare_partition_name) == Super_Partition_List.end())
		Super_Partition_List.push_back(bare_partition_name);
	LOGINFO("Trying to prepare %s from super partition\n", bare_partition_name.c_str());

	std::string blk_device_partition;
#ifdef AB_OTA_UPDATER
	blk_device_partition = bare_partition_name + PartitionManager.Get_Active_Slot_Suffix();
#else
	blk_device_partition = bare_partition_name;
#endif

	FstabEntry fstabEntry = {
        .blk_device =  blk_device_partition,
        .mount_point = twrpPart->Get_Mount_Point(),
        .fs_type = twrpPart->Current_File_System,
        .fs_mgr_flags.logical = twrpPart->Is_Super,
    };

    fstab.emplace_back(fstabEntry);
    if (!fs_mgr_update_logical_partition(&fstabEntry)) {
        // Fox: on-demand dm node creation. The boot-time full-table pass
        // can miss partitions (uevent/dongle storm tearing down dm,
        // foreign LP tables), and without a node the mount below can
        // never succeed ("unable to update logical partition" + invisible
        // in the Mount menu — field case: ColorOS erofs system_b present
        // in metadata but with no /dev/block/mapper entry). siw maps
        // exactly one partition from live metadata; no-op when present.
        std::string full = bare_partition_name + PartitionManager.Get_Active_Slot_Suffix();
        std::string node = "/dev/block/mapper/" + full;
        struct stat st;
        if (stat(node.c_str(), &st) != 0) {
            std::string cmd = "/system/bin/siw map --partition " + full + " " + Get_Super_Partition();
            std::string result;
            LOGINFO("Fox: dm node %s missing, creating via siw\n", node.c_str());
            if (TWFunc::Exec_Cmd(cmd, result) != 0) {
                LOGINFO("Fox: siw map failed for %s: %s\n", full.c_str(), result.c_str());
            } else if (fs_mgr_update_logical_partition(&fstabEntry)) {
                LOGINFO("Fox: dm node %s created on demand\n", node.c_str());
                goto updated;
            }
        }
        LOGINFO("unable to update logical partition: %s\n", twrpPart->Get_Mount_Point().c_str());
        return false;
    }
updated:

	while (access(fstabEntry.blk_device.c_str(), F_OK) != 0) {
		usleep(100);
	}

	twrpPart->Set_Block_Device(fstabEntry.blk_device);
	twrpPart->Update_Size(true);
	twrpPart->Set_Can_Be_Backed_Up(false);
	twrpPart->Set_Can_Be_Wiped(false);

	TWFunc::Mapper_to_BootDevice(fstabEntry.blk_device, bare_partition_name);
	property_set("twrp.super.symlinks_created", "true");

    return true;
}

bool TWPartitionManager::Prepare_All_Super_Volumes() {
	bool status = true;
	std::vector<TWPartition*>::iterator iter;

	for (iter = Partitions.begin(); iter != Partitions.end();) {
		if ((*iter)->Is_Super) {
			if (!Prepare_Super_Volume(*iter)) {
				status = false;
				// Erase without touching the erased element: the old
				// erase(iter--) + unconditional Output_Partition(*iter)
				// dereferenced end() when the failed volume was last
				// (field SIGSEGV). (No delete: callers may still hold
				// the pointer; leak is safer than dangling here.)
				iter = Partitions.erase(iter);
				continue;
			}
			PartitionManager.Output_Partition(*iter);
		}
		++iter;
	}
	Update_System_Details();
	return status;
}

std::string TWPartitionManager::Get_Super_Partition() {
	int slot_number = Get_Active_Slot_Display() == "A" ? 0 : 1;
	std::string super_device = fs_mgr_get_super_partition_name(slot_number);
	return "/dev/block/by-name/" + super_device;
}

void TWPartitionManager::Setup_Super_Devices() {
	std::string superPart = Get_Super_Partition();
	android::fs_mgr::CreateLogicalPartitions(superPart);
}

void TWPartitionManager::Setup_Super_Partition() {
	TWPartition* superPartition = new TWPartition();
	std::string superPart = Get_Super_Partition();

	superPartition->Backup_Path = "/super";
	superPartition->Mount_Point = "/super";
	superPartition->Actual_Block_Device = superPart;
	superPartition->Alternate_Block_Device = superPart;
	superPartition->Backup_Display_Name = "Super (";
	// Add first 4 items to fstab as logical that you would like to display in Backup_Display_Name
	// for the Super partition
	int list_size = Super_Partition_List.size();
	int orig_list_size = list_size;
	int max_display_size = 3; // total of 4 items since we start at 0

	for (auto partition: Super_Partition_List) {
		superPartition->Backup_Display_Name = superPartition->Backup_Display_Name + partition;
		if ((orig_list_size - list_size) == max_display_size) {
			break;
		}
		if (list_size != 1)
			superPartition->Backup_Display_Name = superPartition->Backup_Display_Name + " ";
		list_size--;
	}
	superPartition->Backup_Display_Name += ")";
	superPartition->Can_Flash_Img = true;
	superPartition->Current_File_System = "emmc";
	superPartition->Can_Be_Backed_Up = true;
	superPartition->Is_Present = true;
	superPartition->Is_SubPartition = false;
	superPartition->Setup_Image();
	Add_Partition(superPartition);
	PartitionManager.Output_Partition(superPartition);
}

bool TWPartitionManager::Get_Super_Status() {
	return access(Get_Super_Partition().c_str(), F_OK) == 0;
}

bool TWPartitionManager::Recreate_Logs_Dir() {
#ifdef TW_INCLUDE_FBE
	struct passwd pd;
	struct passwd *pwdptr = &pd;
	struct passwd *tempPd;
	char pwdBuf[512];
	int uid = 0, gid = 0;

	if ((getpwnam_r("system", pwdptr, pwdBuf, sizeof(pwdBuf), &tempPd)) != 0) {
		LOGERR("unable to get system user id\n");
		return false;
	} else {
		struct group grp;
		struct group *grpptr = &grp;
		struct group *tempGrp;
		char grpBuf[512];

		if ((getgrnam_r("cache", grpptr, grpBuf, sizeof(grpBuf), &tempGrp)) != 0) {
			LOGERR("unable to get cache group id\n");
			return false;
		} else {
			uid = pd.pw_uid;
			gid = grp.gr_gid;
			std::string abLogsRecoveryDir(DATA_LOGS_DIR);
			abLogsRecoveryDir += "/recovery/";

			if (!TWFunc::Create_Dir_Recursive(abLogsRecoveryDir, S_IRWXU | S_IRWXG | S_IWGRP | S_IXGRP, AID_MEDIA_RW, AID_MEDIA_RW)) {
				LOGERR("Unable to recreate %s\n", abLogsRecoveryDir.c_str());
				return false;
			}
			if (setfilecon(abLogsRecoveryDir.c_str(), "u:object_r:cache_file:s0") != 0) {
				LOGERR("Unable to set contexts for %s\n", abLogsRecoveryDir.c_str());
				return false;
			}
		}
	}
#endif
	return true;
}

void TWPartitionManager::Unlock_Block_Partitions() {
	int fd, OFF = 0;

	const std::string block_path = "/dev/block/";
	DIR* d = opendir(block_path.c_str());
	if (d != NULL) {
		struct dirent* de;
		while ((de = readdir(d)) != NULL) {
			if (de->d_type == DT_BLK) {
				std::string block_device = block_path + de->d_name;
				if ((fd = open(block_device.c_str(), O_RDONLY | O_CLOEXEC)) < 0) {
					#ifdef OF_LOOP_DEVICE_ERRORS_TO_LOG
					LOGINFO("unable to open block device %s: %s\n", block_device.c_str(), strerror(errno));
					#else
					LOGERR("unable to open block device %s: %s\n", block_device.c_str(), strerror(errno));
					#endif
					continue;
				}
				if (ioctl(fd, BLKROSET, &OFF) == -1) {
					#ifdef OF_LOOP_DEVICE_ERRORS_TO_LOG
					LOGINFO("Unable to unlock %s: %s\n", block_device.c_str(), strerror(errno));
					#else
					LOGERR("Unable to unlock %s: %s\n", block_device.c_str(), strerror(errno));
					#endif
					continue;
				}
				close(fd);
			}
		}
		closedir(d);
	}
}

// OFOX: destroy a logical partition tolerantly. The stock single-shot
// DestroyLogicalPartition fails with EBUSY when the node is still mounted
// (our own fw/ko staging mounts, vold/ueventd probes) or transiently open,
// which used to fail the whole format with "Unable to unmap dynamic
// partitions" until a manual retry. Unmount (lazy fallback) + retries.
static bool FoxRemoveDmDevice(const std::string& name);

// Fox: true when a dm device with this kernel name exists right now.
// Device-mapper minors are recycled (field case: by-name/vendor stuck at a
// dead dm-0 while vendor_a lives on dm-5), so cached dm-N paths prove
// nothing — the kernel name under /sys/block/dm-*/dm/name is the truth,
// the same source the dm-watch service publishes to /tmp/fox_dm_state.
// Pure sysfs scan, no libdm linkage needed.
static bool FoxDmDeviceExists(const std::string& name) {
	DIR* d = opendir("/sys/block");
	if (d == NULL)
		return false;
	struct dirent* de;
	char namebuf[128];
	while ((de = readdir(d)) != NULL) {
		if (strncmp(de->d_name, "dm-", 3) != 0)
			continue;
		std::string f = std::string("/sys/block/") + de->d_name + "/dm/name";
		FILE* fp = fopen(f.c_str(), "r");
		if (!fp)
			continue;
		bool hit = (fgets(namebuf, sizeof(namebuf), fp) != NULL
			&& strncmp(namebuf, name.c_str(), name.size()) == 0
			&& (namebuf[name.size()] == '\n' || namebuf[name.size()] == '\0'));
		fclose(fp);
		if (hit) {
			closedir(d);
			return true;
		}
	}
	closedir(d);
	return false;
}

// Fox: stable_partition predicate — super volumes sort before everything.
// Static member (TWPartitionManager is a friend of TWPartition, so Is_Super
// is visible here; a free function is not).
bool TWPartitionManager::Fox_Is_Super_Partition(TWPartition* p) {
	return p != NULL && p->Is_Super;
}

// Fox: live dm kernel names right now (one per /sys/block/dm-*/dm/name).
// Same truth as FoxDmDeviceExists, in bulk for the rescan below.
static std::vector<std::string> FoxLiveDmNames(void) {
	std::vector<std::string> names;
	DIR* d = opendir("/sys/block");
	if (d == NULL)
		return names;
	struct dirent* de;
	char namebuf[128];
	while ((de = readdir(d)) != NULL) {
		if (strncmp(de->d_name, "dm-", 3) != 0)
			continue;
		std::string f = std::string("/sys/block/") + de->d_name + "/dm/name";
		FILE* fp = fopen(f.c_str(), "r");
		if (!fp)
			continue;
		if (fgets(namebuf, sizeof(namebuf), fp) != NULL) {
			std::string n = namebuf;
			while (!n.empty() && (n.back() == '\n' || n.back() == '\r'))
				n.pop_back();
			if (!n.empty())
				names.push_back(n);
		}
		fclose(fp);
	}
	closedir(d);
	return names;
}

// Fox: runtime dm truth interception (see declaration in partitions.hpp).
// Unmap_Super_Devices ERASES Is_Super objects from the Partitions vector,
// and first-stage/staging churn (handoff teardown, siw map/unmap, ueventd
// races) invalidates cached dm-N paths — so a dm device mapped AFTER
// startup (field case: manual `siw map` after Unmap, keep-listed vendor
// nodes) has no TWRP object and the mount menu, backup and Mount() all
// report "unable to find partition" even though the kernel device is live.
// Runs at the top of Update_System_Details, Get_Partition_List and
// Mount_By_Path: every live dm device whose LP base exists in
// /etc/recovery.fstab but has no TWRP object gets one replayed from its
// fstab line (same per-line flow as Process_Fstab: Process_Fstab_Line +
// Prepare_Super_Volume). Covers ALL dm blocks generically (bare-name match
// on `logical` lines, slot suffix stripped; system -> /system_root via
// Get_Android_Root_Path). Never deletes: a stale object with a dead path
// fails Mount gracefully and is cleaned by the next Unmap.
void TWPartitionManager::Fox_Rescan_Super_Volumes(void) {
	std::vector<std::string> live = FoxLiveDmNames();
	// Live bare bases (slot suffix stripped) for the delete-pass below.
	std::vector<std::string> live_bares;
	if (!live.empty()) {
		for (size_t i = 0; i < live.size(); i++) {
			std::string bare = live[i];
			if (bare.size() > 4 && bare.compare(bare.size() - 4, 4, "-cow") == 0)
				continue;
			size_t n = bare.size();
			if (n > 2 && bare[n - 2] == '_' && (bare[n - 1] == 'a' || bare[n - 1] == 'b'))
				bare.erase(n - 2);
			if (std::find(live_bares.begin(), live_bares.end(), bare) == live_bares.end())
				live_bares.push_back(bare);
		}
	}
	bool changed = false;
	// Delete-pass: drop Is_Super objects whose dm device is gone behind
	// TWRP's back (field case: manual `siw unmap` leaves a dead menu entry
	// that no update trigger cleans). Only unmounted ones — a mounted
	// node is busy by definition and siw refuses to remove it anyway.
	// Never touches non-super partitions.
	for (std::vector<TWPartition*>::iterator it = Partitions.begin();
			it != Partitions.end();) {
		TWPartition* p = *it;
		bool drop = false;
		if (p->Is_Super && !p->Is_Mounted()) {
			std::string bare = Get_Bare_Partition_Name(p->Get_Mount_Point());
			if (std::find(live_bares.begin(), live_bares.end(), bare)
					== live_bares.end())
				drop = true;
		}
		if (drop) {
			LOGINFO("FoxRescan: dropping %s (dm device gone)\n",
				p->Get_Mount_Point().c_str());
			delete p;
			it = Partitions.erase(it);
			changed = true;
		} else {
			++it;
		}
	}
	if (live.empty()) {
		if (changed)
			Write_Fstab();
		return;
	}
	// Fast path: every live device already has an object — nothing to do,
	// and the fstab is never even opened.
	bool missing = false;
	std::vector<std::string> bares;
	bares.reserve(live.size());
	for (size_t i = 0; i < live.size(); i++) {
		std::string bare = live[i];
		// Skip snapshot leftovers, never LP devices.
		if (bare.size() > 4 && bare.compare(bare.size() - 4, 4, "-cow") == 0)
			continue;
		// Strip the slot suffix (system_a -> system); slotless keeps
		// its full name.
		size_t n = bare.size();
		if (n > 2 && bare[n - 2] == '_' && (bare[n - 1] == 'a' || bare[n - 1] == 'b'))
			bare.erase(n - 2);
		bares.push_back(bare);
		std::string mnt = (bare == "system")
			? Get_Android_Root_Path()
			: "/" + bare;
		if (Find_Partition_By_Path(mnt) == NULL)
			missing = true;
	}
	if (!missing)
		return;
	// Build bare-name -> fstab-line map for `logical` entries only.
	std::map<std::string, std::string> logical_lines;
	FILE* fstabFile = fopen("/etc/recovery.fstab", "rt");
	if (fstabFile == NULL)
		return;
	char fstab_line[MAX_FSTAB_LINE_LENGTH];
	while (fgets(fstab_line, sizeof(fstab_line), fstabFile) != NULL) {
		if (fstab_line[0] == '#' || strstr(fstab_line, "swap") != NULL)
			continue;
		if (strstr(fstab_line, "logical") == NULL)
			continue;
		// First whitespace-separated token is the LP base name.
		size_t k = 0;
		while (fstab_line[k] != '\0' && fstab_line[k] > 32)
			k++;
		if (k == 0)
			continue;
		logical_lines[std::string(fstab_line, k)] = fstab_line;
	}
	fclose(fstabFile);
	if (logical_lines.empty())
		return;
	for (size_t i = 0; i < bares.size(); i++) {
		const std::string& bare = bares[i];
		std::string mnt = (bare == "system")
			? Get_Android_Root_Path()
			: "/" + bare;
		if (Find_Partition_By_Path(mnt) != NULL)
			continue;
		std::map<std::string, std::string>::iterator it = logical_lines.find(bare);
		if (it == logical_lines.end())
			continue;
		TWPartition* partition = new TWPartition();
		// Process_Fstab_Line takes const char*; NULL flags = stock fallback.
		if (partition->Process_Fstab_Line(it->second.c_str(), false, NULL)) {
			if (partition->Is_Super && !Prepare_Super_Volume(partition)) {
				delete partition;
				continue;
			}
			// Fox: super volumes live at the very top (mount menu and
			// /etc/fstab both follow vector order) — insert into the
			// super block, not at the tail.
			if (partition->Is_Super) {
				std::vector<TWPartition*>::iterator pos = Partitions.begin();
				while (pos != Partitions.end() && (*pos)->Is_Super)
					++pos;
				Partitions.insert(pos, partition);
			} else {
				Partitions.push_back(partition);
			}
			changed = true;
			LOGINFO("FoxRescan: re-added %s for live dm device %s\n",
				mnt.c_str(), live[i].c_str());
		} else {
			delete partition;
		}
	}
	// Fox: stable super-first order for the whole vector (mount menu and
	// Write_Fstab follow it). Covers the startup order too — Process_Fstab
	// calls this rescan before returning.
	std::stable_partition(Partitions.begin(), Partitions.end(),
		Fox_Is_Super_Partition);
	if (changed)
		Write_Fstab();
}

static bool DestroyLogicalPartition_Retry(const std::string& name) {
	std::string path = "/dev/block/mapper/" + name;
	// Fox: destroying a name with no live dm device is a no-op success
	// (field case: vendor_a never (re)mapped after the first-stage handoff
	// tore it down — failing the whole Unmap/format over an already-gone
	// node is wrong). A live-but-held node still goes through the retry
	// path below and fails EBUSY, as it should.
	if (!FoxDmDeviceExists(name)) {
		LOGINFO("logical partition %s has no live dm device, skipping\n", name.c_str());
		return true;
	}
	umount2(path.c_str(), 0);
	umount2(path.c_str(), MNT_DETACH);
	for (int i = 0; i < 5; i++) {
		if (DestroyLogicalPartition(name)) {
			if (i > 0)
				LOGINFO("destroyed logical partition %s on attempt %d\n", name.c_str(), i + 1);
			return true;
		}
		LOGINFO("destroy logical partition %s failed (attempt %d), retrying\n", name.c_str(), i + 1);
		sleep(1);
		umount2(path.c_str(), MNT_DETACH);
	}
	// Fox (malibu format-data, grizzly exp nodes): the mapper sweep can hit
	// a dm node with NO LP metadata entry (field cases: bare vendor_dlkm
	// on grizzly while metadata holds vendor_dlkm_b; userdata_exp.ai_256m
	// and siblings with no usable LP record — creator unknown, node is
	// real). liblp answers ENOENT/ENXIO, or EINVAL when it refuses the
	// node outright; retrying liblp is futile either way. Remove the
	// device directly via DM_DEV_REMOVE so one stray node no longer fails
	// the whole format ("Unable to unmap dynamic partitions"). A
	// mounted/in-use node still fails EBUSY (correct); anything else
	// fails loudly below with its errno preserved for the log.
	if (errno == ENOENT || errno == ENXIO || errno == EINVAL) {
		LOGINFO("no LP entry for %s (liblp errno=%d %s), removing dm device directly\n",
			name.c_str(), errno, strerror(errno));
		if (FoxRemoveDmDevice(name))
			return true;
	}
	LOGERR("destroy logical partition %s failed after retries: %s\n", name.c_str(), strerror(errno));
	return false;
}

// Fox: direct DM_DEV_REMOVE for mapper nodes liblp doesn't know about.
// True when the device is gone (or was never there); false otherwise
// (EBUSY keeps failing the format, as it should).
static bool FoxRemoveDmDevice(const std::string& name) {
	int fd = open("/dev/device-mapper", O_RDWR);
	if (fd < 0) {
		LOGERR("FoxRemoveDmDevice: cannot open /dev/device-mapper: %s\n", strerror(errno));
		return false;
	}
	const size_t bufsize = sizeof(struct dm_ioctl) + 4096;
	struct dm_ioctl* io = (struct dm_ioctl*)calloc(1, bufsize);
	if (!io) {
		close(fd);
		return false;
	}
	// Stamp a floor version, not headers: kernels reject any ioctl whose
	// user minor exceeds their own (EINVAL "ioctl interface mismatch";
	// live case headers 4.48 vs 6.1/5.x stock kernels). A low stamp is
	// accepted everywhere we boot (5.10 -> 6.12), and DM_DEV_REMOVE with
	// a name-only payload needs no features, so nothing is lost.
	io->version[0] = DM_VERSION_MAJOR;
	io->version[1] = 0;
	io->version[2] = 0;
	io->data_size = bufsize;
	io->data_start = sizeof(struct dm_ioctl);
	snprintf(io->name, sizeof(io->name), "%s", name.c_str());
	bool ok = ioctl(fd, DM_DEV_REMOVE, io) == 0;
	int e = errno;
	if (ok)
		LOGINFO("FoxRemoveDmDevice: removed dm device %s directly (no LP entry)\n", name.c_str());
	else
		LOGERR("FoxRemoveDmDevice: remove %s failed: %s\n", name.c_str(), strerror(e));
	free(io);
	close(fd);
	if (ok)
		return true;
	return e == ENOENT || e == ENXIO;
}

// Fox: stock first-stage fstab location for this hardware. The booted
// slot's stock image always matches the hardware 1:1, so normally exactly
// one non-fips family fstab exists next to the -fips/zram/persist motorcade.
// Anything ambiguous (or a missing first_stage) yields "": legacy path.
static std::string FoxStockFstabPath(void) {
	const char* dirpath = "/first_stage_ramdisk/system/etc";
	DIR* d = opendir(dirpath);
	if (d == NULL)
		return "";
	std::string fam = android::base::GetProperty("ro.recovery.soc_family", "");
	std::string exact, single, second;
	struct dirent* de;
	while ((de = readdir(d)) != NULL) {
		std::string n = de->d_name;
		if (n.compare(0, 6, "fstab.") != 0)
			continue;
		std::string suf = n.substr(6);
		if (suf.empty() || suf.find("fips") != std::string::npos
				|| suf.find("zram") != std::string::npos || suf.find("persist") != std::string::npos
				|| suf.find("efs") != std::string::npos || suf.find("modem") != std::string::npos)
			continue;
		if (!fam.empty() && suf == fam) {
			exact = std::string(dirpath) + "/" + n;
			break;
		}
		if (single.empty())
			single = std::string(dirpath) + "/" + n;
		else
			second = std::string(dirpath) + "/" + n;
	}
	closedir(d);
	if (!exact.empty())
		return exact;
	if (!single.empty() && second.empty())
		return single;
	return "";
}

// Fox: parse the live /data line's multi-device set (libfs_mgr
// ParseUserDevices mirror). device=zoned|exp|exp_alias:<path> entries with a
// node that exists on this unit form the set; missing nodes (zoned on some
// SKUs, DFE-stripped units) are skipped loudly, never guessed.
static FoxDataDevices FoxParseStockDataDevices(void) {
	// Parsed fresh on every call (one small file): no stale snapshot across
	// ueventd races, and guards in other translation units always see the
	// live tree. First_stage is immutable for the booted slot.
	FoxDataDevices out;
	std::string path = FoxStockFstabPath();
	if (path.empty()) {
		LOGINFO("FoxFstab: no stock family fstab found\n");
		return out;
	}
	FILE* f = fopen(path.c_str(), "r");
	if (!f) {
		LOGINFO("FoxFstab: cannot open %s\n", path.c_str());
		return out;
	}
	LOGINFO("FoxFstab: parsing %s\n", path.c_str());
	char linebuf[4096];
	while (fgets(linebuf, sizeof(linebuf), f) != NULL) {
		if (linebuf[0] == '#' || linebuf[0] == '\n')
			continue;
		// fields: src mnt fstype mnt_flags fs_mgr_flags...
		std::istringstream iss(linebuf);
		std::vector<std::string> fields;
		std::string tok;
		while (iss >> tok)
			fields.push_back(tok);
		if (fields.size() < 5 || fields[1] != "/data")
			continue;
		if (fields[2] != "f2fs")
			continue;  // only the f2fs line carries the live device set
		std::vector<std::string> flags = android::base::Split(fields[4], ",");
		for (size_t i = 0; i < flags.size(); i++) {
			if (flags[i].compare(0, 7, "device=") != 0)
				continue;
			std::string arg = flags[i].substr(7);
			size_t colon = arg.find(':');
			if (colon == std::string::npos) {
				LOGINFO("FoxFstab: malformed device= flag '%s', skipping\n", flags[i].c_str());
				continue;
			}
			std::string kind = arg.substr(0, colon), dev = arg.substr(colon + 1);
			if (kind != "zoned")
				out.declared_exp++;
			if (kind != "zoned" && kind != "exp" && kind != "exp_alias") {
				LOGERR("FoxFstab: unknown device kind '%s' — refusing to guess the set (fail closed)\n",
					kind.c_str());
				out.has_unknown = true;
				continue;
			}
			if (access(dev.c_str(), F_OK) != 0) {
				LOGINFO("FoxFstab: %s absent on this unit, skipping\n", dev.c_str());
				continue;
			}
			if (kind == "zoned")
				out.is_zoned = true;
			else
				out.has_exp = true;
			out.devices.push_back(dev);
			out.aliased.push_back(kind == "exp_alias" ? 1 : 0);
			out.zoned.push_back(kind == "zoned" ? 1 : 0);
		}
		if (out.has_unknown)
			break;
		out.valid = true;
		break;
	}
	fclose(f);
	if (out.has_unknown) {
		LOGERR("FoxFstab: unknown device kind present — set rejected (fail closed)\n");
		out.valid = false;
		out.devices.clear();
		out.has_exp = false;
	}
	LOGINFO("FoxFstab: /data set: %zu device(s), zoned=%d, declared_exp=%d\n",
		out.devices.size(), out.is_zoned ? 1 : 0, out.declared_exp);
	return out;
}

// Fox: unmount every mount sourced from the crypto dm stack and everything
// below /data//sdcard, children first, never lazy. A detached f2fs can write
// its superblock back after the discard and Android would then miss the wipe,
// so EINVAL/ENOENT (already gone) are tolerated but anything else — including
// EBUSY — fails loudly: close whatever holds /data and retry, nothing is
// destroyed before this returns true.
static bool FoxUnmountDataStack(const std::vector<std::string>& dm_srcs) {
	std::string text;
	if (!android::base::ReadFileToString("/proc/self/mounts", &text)) {
		LOGERR("FoxTeardown: unable to read /proc/self/mounts\n");
		return false;
	}
	std::vector<std::string> targets;
	std::istringstream ms(text);
	std::string mline;
	while (std::getline(ms, mline)) {
		std::istringstream ls(mline);
		std::string src, dir;
		if (!(ls >> src >> dir))
			continue;
		bool ours = (dir == "/data" || dir.compare(0, 6, "/data/") == 0
				|| dir == "/sdcard" || dir.compare(0, 8, "/sdcard/") == 0);
		if (!ours) {
			for (size_t i = 0; i < dm_srcs.size() && !ours; i++)
				ours = (src == dm_srcs[i]);
		}
		if (ours)
			targets.push_back(dir);
	}
	std::sort(targets.begin(), targets.end(),
		[](const std::string& a, const std::string& b) { return a.size() > b.size(); });
	for (size_t i = 0; i < targets.size(); i++) {
		if (umount2(targets[i].c_str(), 0) != 0 && errno != EINVAL && errno != ENOENT) {
			LOGERR("FoxTeardown: %s still in use (%s). Close whatever is using it and try again.\n",
				targets[i].c_str(), strerror(errno));
			return false;
		}
		LOGINFO("FoxTeardown: unmounted %s\n", targets[i].c_str());
	}
	return true;
}

// Fox: reverse-order teardown of the decrypted /data stack (multi-device
// only; empty set = no-op). Attach is dm mappings first, mount last —
// detach in reverse: unmount the stack, then remove the mappings top-down
// (userdata first, then the parsed user_devices by mapper name). Anything
// still held fails here, before the point of no return, so a half-torn
// stack is impossible.
// Fox: mapper names for the parsed set (userdata first, then user_devices
// by by-name leaf — the dm name equals the by-name leaf on Pixels).
static std::vector<std::string> FoxDmNames(const FoxDataDevices& dd) {
	std::vector<std::string> names;
	names.push_back("userdata");
	for (size_t i = 0; i < dd.devices.size(); i++)
		names.push_back(dd.devices[i].substr(dd.devices[i].find_last_of('/') + 1));
	return names;
}

static std::vector<std::string> FoxDmSrcs(const FoxDataDevices& dd) {
	std::vector<std::string> srcs;
	std::vector<std::string> names = FoxDmNames(dd);
	for (size_t i = 0; i < names.size(); i++)
		srcs.push_back("/dev/block/mapper/" + names[i]);
	return srcs;
}

// Fox: quiesce only — unmount the decrypted stack, no destruction. Fully
// reversible (reboot or remount restores it); runs before the merge check so
// that Unmap operates on an unmounted stack.
static bool FoxQuiesceDataStack(const FoxDataDevices& dd) {
	if (!dd.valid || !dd.has_exp)
		return true;  // legacy single/zoned-only: untouched
	return FoxUnmountDataStack(FoxDmSrcs(dd));
}

// Fox: destructive half — remove the dm mappings top-down (userdata first).
// Runs only after the merge check passed: this is past the point of no
// return for the in-memory stack (a reboot recreates it via decrypt, keys
// are still in /metadata), but before the first truly irreversible step
// (userdata discard).
static bool FoxRemoveDataMappings(const FoxDataDevices& dd) {
	if (!dd.valid || !dd.has_exp)
		return true;  // legacy single/zoned-only: untouched
	std::vector<std::string> names = FoxDmNames(dd);
	// Safety net: fstab is the primary truth (immune to DFE/snapshots),
	// but a live mapper node not in the parsed set (late ueventd, alias
	// drift) must not survive either — union with the live scan.
	DIR* d = opendir("/dev/block/mapper");
	if (d != NULL) {
		struct dirent* de;
		while ((de = readdir(d)) != NULL) {
			std::string n = de->d_name;
			if (n != "zoned_device" && n.compare(0, 12, "userdata_exp") != 0)
				continue;
			bool known = false;
			for (size_t i = 0; i < names.size() && !known; i++)
				known = (names[i] == n);
			if (!known) {
				LOGINFO("FoxTeardown: live mapper %s not in fstab set, adding\n", n.c_str());
				names.push_back(n);
			}
		}
		closedir(d);
	}
	for (size_t i = 0; i < names.size(); i++) {
		std::string mp = "/dev/block/mapper/" + names[i];
		if (access(mp.c_str(), F_OK) != 0) {
			LOGINFO("FoxTeardown: %s already gone, skipping\n", names[i].c_str());
			continue;
		}
		LOGINFO("FoxTeardown: removing dm mapping %s\n", names[i].c_str());
		if (!FoxRemoveDmDevice(names[i]))
			return false;
	}
	return true;
}

// Fox: stock-mirror userdata erase (discard + blank verification). Only ever
// the raw userdata partition itself: realpath must resolve to
// /dev/block/by-name/userdata and never under /dev/block/dm-. discard is
// BLKSECDISCARD first, plain BLKDISCARD + zeroed first 4 KiB when the device
// cannot do that; *blank reports whether the first 4 KiB read back as
// zeros — the header kill that tells Android's vold to format the
// multi-device set on the next boot. Read-back prefers O_DIRECT (past the
// page cache); a plain-read fallback is used and logged when O_DIRECT is
// unavailable. This verifies the header kill only, never the whole wipe.
static bool FoxEraseUserdata(const std::string& device, bool* blank) {
	*blank = false;
	std::string path;
	struct stat st, userdata_st;
	if (!android::base::Realpath(device, &path) || stat(path.c_str(), &st) != 0
			|| !S_ISBLK(st.st_mode) || path.compare(0, 15, "/dev/block/dm-") == 0
			|| stat("/dev/block/by-name/userdata", &userdata_st) != 0
			|| !S_ISBLK(userdata_st.st_mode) || st.st_rdev != userdata_st.st_rdev) {
		LOGERR("FoxFormat: %s is not the raw userdata device. Nothing was erased.\n",
			device.c_str());
		return false;
	}
	int fd = open(path.c_str(), O_RDWR | O_CLOEXEC);
	uint64_t size = 0;
	if (fd < 0 || ioctl(fd, BLKGETSIZE64, &size) != 0 || size < 4096) {
		LOGERR("FoxFormat: unable to open %s. Nothing was erased.\n", path.c_str());
		if (fd >= 0)
			close(fd);
		return false;
	}
	uint64_t range[2] = {0, size};
	bool discarded = (ioctl(fd, BLKSECDISCARD, &range) == 0);
	if (!discarded) {
		LOGINFO("FoxFormat: secure discard failed, used discard instead\n");
		range[0] = 0;
		range[1] = size;
		discarded = (ioctl(fd, BLKDISCARD, &range) == 0);
	}
	if (!discarded) {
		LOGERR("FoxFormat: unable to discard %s.\n", path.c_str());
		close(fd);
		return false;
	}
	// Always zero the header after any successful discard: secure discard
	// does not promise zeros, and the header-kill read-back below must test
	// what is actually on the medium.
	const char zeros[4096] = {};
	if (::pwrite(fd, zeros, sizeof(zeros), 0) != (ssize_t)sizeof(zeros)
			|| ::fsync(fd) != 0) {
		close(fd);
		return true;  // discarded, but the header kill is unverified
	}
	int dfd = open(path.c_str(), O_RDONLY | O_DIRECT | O_CLOEXEC);
	bool direct = (dfd >= 0);
	if (dfd < 0) {
		// O_DIRECT unsupported here: fall back to a plain read. It can hit
		// the page cache, so a pass proves less — logged honestly.
		LOGINFO("FoxFormat: O_DIRECT unavailable (%s), verifying through page cache\n",
			strerror(errno));
		dfd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
	}
	void* buf = NULL;
	bool zeros_ok = false;
	if (dfd >= 0 && posix_memalign(&buf, 4096, 4096) == 0) {
		ssize_t n;
		do {
			n = ::pread(dfd, buf, 4096, 0);
		} while (n < 0 && errno == EINTR);
		zeros_ok = (n == 4096);
		uint8_t* bytes = static_cast<uint8_t*>(buf);
		for (int i = 0; zeros_ok && i < 4096; i++)
			zeros_ok = (bytes[i] == 0);
		free(buf);
	}
	if (dfd >= 0)
		close(dfd);
	close(fd);
	*blank = zeros_ok;
	if (zeros_ok && !direct)
		LOGINFO("FoxFormat: header reads back zero (page-cache read, weaker proof)\n");
	return true;
}

// Fox: wipe the Trusty secure-storage partition (KeyMint/Gatekeeper leftovers,
// stale fingerprint enrollments confuse the HAL on next setup). Absent node
// (older families) is a clean skip, not an error.
static bool FoxWipeTrustyUserdata(void) {
	const char* path = "/dev/block/by-name/trusty_userdata";
	int fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0) {
		if (errno == ENOENT) {
			LOGINFO("FoxFormat: %s does not exist, skip wiping trusty_userdata\n", path);
			return true;
		}
		LOGERR("FoxFormat: failed to open %s: %s\n", path, strerror(errno));
		return false;
	}
	uint64_t size = 0;
	bool ok = (ioctl(fd, BLKGETSIZE64, &size) == 0);
	if (ok) {
		uint64_t range[2] = {0, size};
		if (ioctl(fd, BLKSECDISCARD, &range) != 0 && ioctl(fd, BLKDISCARD, &range) != 0)
			ok = false;
	}
	if (!ok)
		LOGERR("FoxFormat: failed to wipe %s\n", path);
	else
		LOGINFO("FoxFormat: wiped Trusty user data successfully\n");
	close(fd);
	return ok;
}

// Fox: clear the two Pixel bootloader flags in misc vendor space the stock
// wipe clears: dark theme (10 bytes at vendor offset) and preferred display
// mode (32 bytes at +456), so the next boot starts neutral.
static bool FoxClearMiscFlags(void) {
	std::string err;
	const std::string misc = get_misc_blk_device(&err);
	if (misc.empty()) {
		LOGERR("FoxFormat: unable to find misc: %s\n", err.c_str());
		return false;
	}
	const char theme[10] = {};
	const char display_mode[32] = {};
	bool ok = true;
	if (!write_misc_partition(theme, sizeof(theme), misc, VENDOR_SPACE_OFFSET_IN_MISC, &err)) {
		LOGERR("FoxFormat: failed to clear the dark theme flag: %s\n", err.c_str());
		ok = false;
	}
	if (!write_misc_partition(display_mode, sizeof(display_mode), misc,
			VENDOR_SPACE_OFFSET_IN_MISC + 456, &err)) {
		LOGERR("FoxFormat: failed to clear the preferred resolution: %s\n", err.c_str());
		ok = false;
	}
	return ok;
}

// Fox: stock-mirror Format Data for multi-device /data. Recovery never builds
// the f2fs here: once the start of userdata is blank, Android's vold formats
// every device of the multi-device set on the next boot, as after a stock
// factory reset. Unmap above is trivially clean (teardown removed the stack,
// the sweep skip guards strays); merge check still runs like stock.
// Fox: best-effort discard of one raw node (userdata companions). Missing
// node = clean skip; anything else failing aborts: a half-dirty exp set
// must not pass as wiped (fail closed).
static bool FoxDiscardDevice(const char* path) {
	int fd = open(path, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		if (errno == ENOENT) {
			LOGINFO("FoxFormat: %s absent, skipping discard\n", path);
			return true;
		}
		LOGERR("FoxFormat: cannot open %s: %s\n", path, strerror(errno));
		return false;
	}
	uint64_t size = 0;
	bool ok = (ioctl(fd, BLKGETSIZE64, &size) == 0 && size > 0);
	if (ok) {
		uint64_t range[2] = {0, size};
		if (ioctl(fd, BLKSECDISCARD, &range) != 0
				&& ioctl(fd, BLKDISCARD, &range) != 0)
			ok = false;
	}
	if (!ok)
		LOGERR("FoxFormat: unable to discard %s\n", path);
	close(fd);
	return ok;
}

// Fox: Titan M user-secret wipe via the tensor daemon (NUKE_FROM_ORBIT,
// the same call the stock factory reset makes after data/metadata).
// /dev/gsc0 serves one caller at a time, so the weaver service is stopped
// first and restarted after. No per-generation branch: M1/M2/M3 share the
// stable Nugget protocol; --check reads the firmware string for the log.
static bool FoxWipeTitanM(void) {
	android::base::SetProperty("ctl.stop", "recovery_weaver");
	for (int i = 0; i < 5; i++) {
		if (android::base::GetProperty("init.svc.recovery_weaver", "") == "stopped")
			break;
		sleep(1);
	}
	std::string output;
	int rc = TWFunc::Exec_Cmd("/system/bin/recovery-tensor-daemon titan-wipe --erase", output, true);
	LOGINFO("FoxFormat: titan-wipe output:\n%s", output.c_str());
	android::base::SetProperty("ctl.start", "recovery_weaver");
	if (rc != 0) {
		LOGERR("FoxFormat: Titan M wipe failed\n");
		return false;
	}
	LOGINFO("FoxFormat: wiped Titan M user secrets successfully\n");
	return true;
}

// Fox: exact-geometry mkfs mirror of AOSP fs_mgr_format::format_f2fs
// (recovery context): -g android, project_quota/casefold/compress flags
// (+packed_ssa when the prop says so), -w/-b pagesize, -m iff a zoned
// companion is present, -c per user_device with @alias for exp_alias,
// NO sector count for multi-device sets, NO sload. Built over RAW by-name
// nodes (stock-recovery-identical); the next-boot vold reformat through
// the fresh dm stack stays authoritative.
// use_mapper=false: raw by-name nodes (stock recovery context).
// use_mapper=true:  live dm-crypt nodes (vold context — exact vold args,
// primary included). Superblock stores the paths as passed.
static bool FoxBuildMkfsCommand(const FoxDataDevices& dd, const std::string& primary,
		bool use_mapper, std::string& out) {
	out = "/system/bin/make_f2fs -g android";
	out += " -O project_quota,extra_attr";
	if (android::base::GetBoolProperty("external_storage.casefold.enabled", false))
		out += " -O casefold -C utf8";
	if (android::base::GetBoolProperty("vold.has_compress", false))
		out += " -O compression,extra_attr";
	if (android::base::GetBoolProperty("external_storage.packedssa.enabled", false))
		out += " -O packed_ssa";
	const std::string blk = std::to_string(getpagesize());
	out += " -w " + blk + " -b " + blk;
	if (dd.is_zoned)
		out += " -m";
	for (size_t i = 0; i < dd.devices.size(); i++) {
		std::string leaf = dd.devices[i].substr(dd.devices[i].find_last_of('/') + 1);
		std::string dn = use_mapper ? ("/dev/block/mapper/" + leaf) : dd.devices[i];
		out += " -c ";
		if (i < dd.aliased.size() && dd.aliased[i])
			dn += "@" + leaf;
		out += dn;
	}
	out += " " + primary;
	return true;
}

// Fox: route (a) — build the fs in recovery, verify by mounting it right
// here, unmount. The kernel opens the stored by-name paths (all present),
// no dm nodes needed. Returns true only if mkfs+mount+unmount all succeed.
static bool FoxMkfsAndVerify(const FoxDataDevices& dd, const std::string& primary,
		bool via_mapper) {
	if (!TWFunc::Path_Exists("/system/bin/make_f2fs")) {
		LOGERR("FoxFormat: no make_f2fs, route (a) unavailable\n");
		return false;
	}
	std::string cmd;
	FoxBuildMkfsCommand(dd, primary, via_mapper, cmd);
	LOGINFO("FoxFormat: mkfs cmd: %s\n", cmd.c_str());
	if (TWFunc::Exec_Cmd(cmd) != 0) {
		LOGERR("FoxFormat: mkfs failed, falling back\n");
		return false;
	}
	const char* mnt = "/tmp/fox_mnt_verify";
	mkdir(mnt, 0755);
	bool ok = false;
	if (::mount(primary.c_str(), mnt, "f2fs", 0, "") == 0) {
		LOGINFO("FoxFormat: fresh fs mounts cleanly — geometry verified\n");
		ok = (::umount2(mnt, 0) == 0);
		if (!ok)
			LOGERR("FoxFormat: cannot unmount verify mount: %s\n", strerror(errno));
	} else {
		LOGERR("FoxFormat: fresh fs failed to mount (%s) — geometry rejected, falling back\n",
			strerror(errno));
	}
	rmdir(mnt);
	return ok;
}

static bool FoxFormatDataStock(TWPartition* dat, TWPartition* metadata, const FoxDataDevices& dd,
	bool dm_live, bool* went_stock_route) {
	*went_stock_route = false;
	if (metadata == NULL) {
		gui_msg(Msg(msg::kError, "unable_to_locate=Unable to locate {1}.")("/metadata"));
		return false;
	}
	LOGINFO("FoxFormat: stock-style format for multi-device /data\n");
	// Read-only preflight first: merge check runs on the quiesced
	// (unmounted but still mapped) stack. Unmap never touches crypto dm
	// nodes (sweep skips userdata*/zoned wholly now).
	if (android::base::GetBoolProperty("ro.virtual_ab.enabled", false)) {
#ifndef TW_EXCLUDE_APEX
		twrpApex apex;
		apex.Unmount();
#endif
		metadata->Mount(true);
		if (!PartitionManager.Check_Pending_Merges())
			return false;
	}
	if (dm_live) {
		// Route (a-dm): exactly like the legacy Pixel-8 flow — mkfs through
		// the live crypto stack (vold-exact args, mapper paths + @alias),
		// keys survive in /metadata, /data stays usable in-session. No
		// metadata wipe, no Titan nuke — same security posture as legacy.
		if (FoxMkfsAndVerify(dd, "/dev/block/mapper/userdata", true)) {
			LOGINFO("FoxFormat: route (a-dm) complete, fs verified by mount\n");
			return true;
		}
		LOGINFO("FoxFormat: route (a-dm) failed, falling back to (b)\n");
	}
	// Route (b): discard + key wipe, vold provisions on next boot. First
	// destructive step: remove the dm mappings top-down. Keys still live
	// in /metadata, so a reboot recreates the stack via decrypt.
	*went_stock_route = true;
	if (!FoxRemoveDataMappings(dd))
		return false;
	// TWRP must never again resolve /data to the dead mapper: mirror the
	// Wipe_Encryption epilogue state right here.
	dat->FoxResetDecryptedState();
	// /metadata formats past the point of no return: it must be unmountable.
	if (!metadata->UnMount(true)) {
		LOGERR("FoxFormat: cannot unmount /metadata\n");
		return false;
	}
	LOGINFO("FoxFormat: erasing /data...\n");
	bool success = false;
	LOGINFO("FoxFormat: route (b): discard + vold provisioning\n");
	bool blank = false;
	// Slotless by-name node on every family (SlotSelect is never set for
	// /data); EraseUserdata re-validates the realpath before touching it.
	if (!FoxEraseUserdata("/dev/block/by-name/userdata", &blank))
		return false;
	// Discard every companion LU of the set (zoned is provisioned by the
	// vold mkfs, never discarded here). Crypto-erasure itself is already
	// complete via the /metadata wipe below; this removes stale
	// superblocks/Data that could confuse the next-boot assembly.
	for (size_t i = 0; i < dd.devices.size(); i++) {
		if (i < dd.zoned.size() && dd.zoned[i]) {
			// Zoned companions are provisioned by the vold mkfs, never
			// pre-discarded here (BLKDISCARD is not their API).
			LOGINFO("FoxFormat: leaving zoned device %s to vold provisioning\n",
				dd.devices[i].c_str());
			continue;
		}
		if (!FoxDiscardDevice(dd.devices[i].c_str()))
			return false;
	}
	success = blank;
	if (!blank)
		LOGERR("FoxFormat: header kill unverified (first 4K did not read back zero); Android may not set up /data.\n");
	// Nothing below can be undone: every step runs, failures reported at end.
	LOGINFO("FoxFormat: formatting /metadata...\n");
	if (!PartitionManager.Wipe_By_Path("/metadata")) {
		LOGERR("FoxFormat: /metadata wipe failed\n");
		success = false;
	}
	std::string err;
	if (!WriteMiscMemtagMessage({}, &err)) {
		LOGERR("FoxFormat: failed to reset the memtag message: %s\n", err.c_str());
		success = false;
	}
	// Titan M nuke closes the key loop opened by decrypt: without it the
	// old Weaver slots stay valid. Same order as stock (data/metadata first).
	if (!FoxWipeTitanM())
		success = false;
	if (!FoxWipeTrustyUserdata())
		success = false;
	if (!FoxClearMiscFlags())
		success = false;
	return success;
}

// Fox: multi-device /data detector for other translation units (partition.cpp
// mkfs guards). Fresh parse per call: one small file, no stale-state risk.
bool FoxDataIsMultiDevice(void) {
	FoxDataDevices dd = FoxParseStockDataDevices();
	return dd.valid && dd.has_exp;
}

bool TWPartitionManager::Unmap_Super_Devices() {
	bool destroyed = false;
#ifndef TW_EXCLUDE_APEX
	twrpApex apex;
	apex.Unmount();
#endif
	LOGINFO("Unmap_Super_Devices\n");
	for (auto iter = Partitions.begin(); iter != Partitions.end();) {
		LOGINFO("Checking partition: %s\n", (*iter)->Get_Mount_Point().c_str());
		if ((*iter)->Is_Super) {
			TWPartition *part = *iter;
			std::string bare_partition_name = Get_Bare_Partition_Name((*iter)->Get_Mount_Point());
			std::string blk_device_partition = bare_partition_name;
			if (DataManager::GetIntValue("of_ab_device") == 1 || DataManager::GetStrValue("tw_has_boot_slots") == "1")
				blk_device_partition.append(PartitionManager.Get_Active_Slot_Suffix());
			(*iter)->UnMount(false);
			LOGINFO("removing dynamic partition: %s\n", blk_device_partition.c_str());
			destroyed = DestroyLogicalPartition_Retry(blk_device_partition);
			std::string cow_partition = blk_device_partition + "-cow";
			std::string cow_partition_path = "/dev/block/mapper/" + cow_partition;
			struct stat st;
			if (lstat(cow_partition_path.c_str(), &st) == 0) {
				LOGINFO("removing cow partition: %s\n", cow_partition.c_str());
				destroyed = DestroyLogicalPartition_Retry(cow_partition);
			}
			iter = Partitions.erase(iter);
			delete part;
			if (!destroyed) {
				return false;
			}
		} else {
			++iter;
		}
	}

	const std::string block_path = "/dev/block/mapper/";
	DIR* d = opendir(block_path.c_str());
	if (d != NULL) {
		struct dirent* de;
		while ((de = readdir(d)) != NULL) {
			if (de->d_type == DT_LNK) {
				std::string partition = de->d_name;
				if (strcmp(partition.c_str(),"userdata") != 0
					&& partition.compare(0, 12, "userdata_exp") != 0
					&& partition.compare("zoned_device") != 0) {
					// Fox: crypto dm nodes are Fox-managed (teardown /
					// explicit removal), never LP leftovers: skipping them
					// here also unbreaks legacy format on zoned-present
					// decrypted units, where the sweep used to die EBUSY
					// on the still-mounted zoned mapper.
					// Fox (malibu Format Data, grizzly exp nodes): skip
					// userdata_exp.* alongside userdata. They are vold
					// crypto (fstab device=exp*) dm devices, not LP super
					// volumes, and stay held while /data (dm-7) is mounted:
					// DestroyLogicalPartition answers EINVAL and direct
					// DM_DEV_REMOVE EBUSY, aborting the whole format
					// ("works when not encrypted" — nodes absent there).
					// /data teardown belongs to Wipe_Encryption, not Unmap.
					// Fox: destroy only real dm devices. Slot-less aliases
					// (field case: mapper/vendor_dlkm -> vendor_dlkm_a left
					// by siw map) are symlinks to another mapper entry, not
					// to dm-N: DestroyLogicalPartition answers ENOENT and
					// DM_DEV_REMOVE EINVAL on them, failing the whole unmap
					// over a harmless alias. The suffixed target is handled
					// by its own sweep entry (phase 1 or here).
					std::string alias_target;
					char alias_link[PATH_MAX];
					ssize_t alias_len = readlink((block_path + partition).c_str(),
						alias_link, sizeof(alias_link) - 1);
					if (alias_len > 0) {
						alias_link[alias_len] = '\0';
						const char* alias_base = strrchr(alias_link, '/');
						alias_target = alias_base ? alias_base + 1 : alias_link;
					}
					if (alias_target.compare(0, 3, "dm-") != 0) {
						LOGINFO("skipping mapper alias (not a dm device): %s -> %s\n",
							partition.c_str(), alias_target.c_str());
						continue;
					}
					LOGINFO("removing dynamic partition: %s\n", partition.c_str());
					destroyed = DestroyLogicalPartition_Retry(partition);
					if (!destroyed) {
						closedir(d);
						return false;
					}
				}
			}
		}
	closedir(d);
	}
	return true;
}

bool TWPartitionManager::Check_Pending_Merges() {
	auto sm = android::snapshot::SnapshotManager::NewForFirstStageMount();
	if (!sm) {
		LOGERR("Unable to call snapshot manager\n");
		return false;
	}

	if (!Unmap_Super_Devices()) {
		LOGERR("Unable to unmap dynamic partitions.\n");
		return false;
	}

	auto callback = [&]() -> void {
		double progress;
		sm->GetUpdateState(&progress);
		LOGINFO("waiting for merge to complete: %.2f\n", progress);
	};

	LOGINFO("checking for merges\n");
	if (!sm->HandleImminentDataWipe(callback)) {
		LOGERR("Unable to check merge status\n");
		return false;
	}
	return true;
}

void TWPartitionManager::Check_UsbOtg_Status() {
	static bool mtp_was_enabled;
	static bool usbotg_mounted = false;
	static string usbotg_prim = "";
	static string usbotg_alt = "";
	static TWPartition* usbotg = Find_Partition_By_Path("usb_otg");

	if (usbotg && !usbotg->Primary_Block_Device.empty()) {
		usbotg_prim = usbotg->Primary_Block_Device;
		usbotg_alt = usbotg->Alternate_Block_Device;
	} else return;

	if (TWFunc::Path_Exists(usbotg_prim) || (!usbotg_alt.empty() && TWFunc::Path_Exists(usbotg_alt))) {
		// Auto-mount only once when usb_otg was connected
		if (!usbotg_mounted) goto mount;
	} else if (usbotg_mounted) {
		// Is seems usb_otg was disconnected, so unmount it
		goto unmount;
	}
	return;

mount:
	mtp_was_enabled = TWFunc::Toggle_MTP(false);
	// Fox: evict a lost-race /auto0-N duplicate first. Update_Size
	// skips duplicates (see above), but one may already be mounted
	// from a refresh that ran before the otg-usb link existed — its
	// exfat-fuse already holds this device, so unmount it and let
	// /usb_otg stay the single owner (never two FUSE daemons on one
	// volume).
	for (std::vector<TWPartition*>::iterator dup = Partitions.begin();
	     dup != Partitions.end(); dup++) {
		if ((*dup)->Is_Mounted() &&
		    FoxIsUsbOtgDuplicate((*dup)->Is_SubPartition,
					 (*dup)->SubPartition_Of,
					 (*dup)->Primary_Block_Device)) {
			(*dup)->UnMount(false);
		}
	}
	usbotg->Mount(true);
	usbotg_mounted = true;
	if (PageManager::GetCurrentPage() == "filemanagerlist" && DataManager::GetStrValue("tw_file_location1") == "/usb_otg")
		gui_changePage("filemanagerlist");
	return;

unmount:
	usbotg->UnMount(false);
	usbotg->Is_Present = false;
	usbotg->Size = 0;
	usbotg->Used = 0;
	usbotg->Free = 0;
	usbotg_mounted = false;
	if (PageManager::GetCurrentPage() == "filemanagerlist" && DataManager::GetStrValue("tw_file_location1") == "/usb_otg")
		gui_changePage("filemanagerlist");
	TWFunc::Toggle_MTP(mtp_was_enabled);
}

std::pair<string, string> TWPartitionManager::Get_Partition_Checksums(TWPartition* twrpPart) {
	std::pair<string, string> res;
	string command = "/system/bin/sha256sum -b " + twrpPart->Primary_Block_Device;
	if (!twrpPart)
		return res;

	if (twrpPart->Is_SlotSelect()) {
		TWFunc::Exec_Cmd(command + "_a", res.first);
		TWFunc::Exec_Cmd(command + "_b", res.second);
	} else {
		TWFunc::Exec_Cmd(command, res.first);
	}

	return res;
}

bool TWPartitionManager::Mount_Super_Toggle(const string& arg, bool user_toggle) {
	bool found_rw = false; // if arg == 0, check if at least one partition can be mounted in r/w mode
	std::vector<TWPartition*>::iterator iter;
	for (iter = Partitions.begin(); iter != Partitions.end(); iter++) {
		if ((*iter)->Is_Super) {
			bool need_remount = (*iter)->Is_Mounted() && (*iter)->UnMount(false);

			if (arg == "0" && (*iter)->ReMount_RW(false)) {	// Check the possibility of mounting in r/w, keep Mount_Read_Only flag if unable to mount
				(*iter)->Change_Mount_Read_Only(false);
				found_rw = true;
			} else {
				(*iter)->Change_Mount_Read_Only(true);
			}

			if (need_remount)
				(*iter)->Mount(false);
			else
				(*iter)->UnMount(false);
		}
	}

	if (user_toggle && arg == "0" && !found_rw && Find_Partition_By_Path(Get_Android_Root_Path()) && Find_Partition_By_Path(Get_Android_Root_Path())->Current_File_System == "erofs")
		gui_msg(Msg(msg::kWarning, "erofs_is_ro_fs=EROFS is a read-only file system and cannot be mounted in read/write mode!"));

	return arg == "0" ? found_rw : true;
}
//*
