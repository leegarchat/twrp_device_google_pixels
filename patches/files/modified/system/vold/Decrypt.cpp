/*
 * Copyright (C) 2016 - 2020 The TeamWin Recovery Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "Decrypt.h"
#include "FsCrypt.h"
#include <fscrypt/fscrypt.h>

#include <map>
#include <string>
#include <vector>

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/ioctl.h>
#include <fcntl.h>
#include <limits.h>

#include <keyutils.h>
#include "cutils/properties.h"

#include <openssl/sha.h>
#include <openssl/aes.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/mem.h>
#include <openssl/rand.h>

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <fstream>
#include <future>
#include <algorithm>
#include <chrono>

#include <android/binder_manager.h>
#include <android-base/file.h>
#include <android-base/logging.h>
#include <base/threading/platform_thread.h>
#include <android/hardware/confirmationui/1.0/types.h>
#include <aidl/android/hardware/gatekeeper/IGatekeeper.h>
#include <aidl/android/hardware/security/keymint/HardwareAuthToken.h>
#include <aidl/android/security/authorization/IKeystoreAuthorization.h>
#include <aidl/android/security/apc/BnConfirmationCallback.h>
#include <aidl/android/system/keystore2/IKeystoreService.h>
#include <aidl/android/system/keystore2/ResponseCode.h>
#include <android/hardware/gatekeeper/1.0/IGatekeeper.h>

#include <binder/IServiceManager.h>
#include <binder/IPCThreadState.h>
#include <hardware/hw_auth_token.h>

#include <gatekeeper/GateKeeperResponse.h>

#include <keystore/keystore.h>
#include <keystore/keystore_client.h>
#include <keystore/KeystoreResponse.h>
#include <keystore/keystore_hidl_support.h>
#include <keystore/keystore_return_types.h>
#include <keystore/keymaster_types.h>
#include <keymasterV4_1/Keymaster.h>
#include <keystore/OperationResult.h>
#include <keymint_support/authorization_set.h>
#include <keymasterV4_1/keymaster_utils.h>
#include <KeyMintUtils.h>

extern "C" {
#include "crypto_scrypt.h"
}

#include "fscrypt_policy.h"
#include "HashPassword.h"
#include "KeystoreInfo.hpp"
#include "KeyStorage.h"
#include "Weaver1.h"
#include "android/os/IVold.h"

namespace apc = ::aidl::android::security::apc;
namespace keymint = ::aidl::android::hardware::security::keymint;
namespace ks2 = ::aidl::android::system::keystore2;

using ::aidl::android::hardware::security::keymint::HardwareAuthenticatorType;
using ::aidl::android::hardware::security::keymint::HardwareAuthToken;
using ::aidl::android::hardware::security::keymint::km_utils::authToken2AidlVec;
using aidl::android::system::keystore2::IKeystoreService;
using android::security::keymaster::OperationResult;
using android::hardware::keymaster::V4_1::support::blob2hidlVec;
using AidlGatekeeperVerifyResp = aidl::android::hardware::gatekeeper::GatekeeperVerifyResponse;
using AidlIGatekeeper = aidl::android::hardware::gatekeeper::IGatekeeper;
using android::hardware::gatekeeper::V1_0::GatekeeperResponse;
using GKResponse = ::android::service::gatekeeper::GateKeeperResponse;
using GKResponseCode = ::android::service::gatekeeper::ResponseCode;

inline std::string hidlVec2String(const ::keystore::hidl_vec<uint8_t>& value) {
    return std::string(reinterpret_cast<const std::string::value_type*>(&value[0]), value.size());
}

static bool lookup_ref_key_internal(std::map<userid_t, UserPolicies> key_map, const uint8_t* policy, uint8_t size, uint8_t hex_size, userid_t* user_id) {
	char policy_string_hex[hex_size];
	char key_map_hex[hex_size];
	bytes_to_hex(policy, size, policy_string_hex);

    for (std::map<userid_t, UserPolicies>::iterator it=key_map.begin(); it!=key_map.end(); ++it) {
		bytes_to_hex(reinterpret_cast<const uint8_t*>(&it->second.internal.key_raw_ref[0]), size, key_map_hex);
		std::string key_map_hex_string = std::string(key_map_hex);
		if (key_map_hex_string == policy_string_hex) {
            *user_id = it->first;
            return true;
        }
    }
    return false;
}

extern "C" bool lookup_ref_key(fscrypt_policy* fep, uint8_t* policy_type) {
	userid_t user_id = 0;
	std::string policy_type_string;

	uint8_t *descriptor = get_policy_descriptor(fep);
	uint8_t hex_size = get_policy_size(fep, true);
	uint8_t size = get_policy_size(fep, false);
	char policy_hex[hex_size];
	bytes_to_hex(descriptor, size, policy_hex);
	if (std::strncmp((const char*)descriptor, de_key_raw_ref.c_str(), size) == 0) {
		policy_type_string = std::to_string(fep->version) + SYSTEM_DE_FSCRYPT_POLICY;
		memcpy(policy_type, policy_type_string.data(), policy_type_string.size());
		return true;
	}
	if (!lookup_ref_key_internal(s_de_policies, descriptor, size, hex_size, &user_id)) {
		if (!lookup_ref_key_internal(s_ce_policies, descriptor, size, hex_size, &user_id)) return false;
		else policy_type_string = std::to_string(fep->version) + USER_CE_FSCRYPT_POLICY + std::to_string(user_id);

	} else policy_type_string = std::to_string(fep->version) + USER_DE_FSCRYPT_POLICY + std::to_string(user_id);

	memcpy(policy_type, policy_type_string.data(), policy_type_string.size());
	printf("storing policy type: %s\n", policy_type);
	return true;
}

extern "C" bool lookup_ref_tar(fscrypt_policy *fep, uint8_t* policy) {
	if (fep->version < FSCRYPT_POLICY_V1 || fep->version > FSCRYPT_POLICY_V2) {
		printf("Unexpected version: %d\n", (int)fep->version);
 		return false;
 	}
	uint8_t hex_size, size, *descriptor;
	hex_size = get_policy_size(fep, true);
	size = get_policy_size(fep, false);
	descriptor = get_policy_descriptor(fep);
	std::string policy_type_string = std::string((char *) descriptor);
	char policy_hex[hex_size];
	bytes_to_hex(descriptor, size, policy_hex);
	if (policy_type_string.substr(1, 2) == SYSTEM_DE_KEY) {
		memcpy(policy, de_key_raw_ref.data(), de_key_raw_ref.size());
		return true;
	}

	std::string raw_ref;

	if (policy_type_string.substr(1, 1) == USER_DE_KEY) {
		userid_t user_id = std::stoi(policy_type_string.substr(3, 4).c_str());
		if (lookup_key_ref(s_de_policies, user_id, &raw_ref)) {
			memcpy(policy, raw_ref.data(), raw_ref.size());
		} else {
			return false;
		}
	} else if (policy_type_string.substr(1, 1) == USER_CE_KEY) {
		userid_t user_id = std::stoi(policy_type_string.substr(3, 4).c_str());
		if (lookup_key_ref(s_ce_policies, user_id, &raw_ref)) {
			memcpy(policy, raw_ref.data(), raw_ref.size());
		} else {
			return false;
		}
	} else {
		printf("unknown policy type: %s\n", descriptor);
		return false;
	}
	return true;
}

extern "C" bool Decrypt_DE() {
	printf("Attempting to initialize DE keys\n");
	if (!fscrypt_initialize_systemwide_keys()) { // this deals with the overarching device encryption
		printf("fscrypt_initialize_systemwide_keys returned fail\n");
		return false;
	}
	if (!fscrypt_init_user0()) {
		printf("fscrypt_init_user0 returned fail\n");
		return false;
	}
	return true;
}

extern "C" bool Reset_FBE_Caches() {
	return fscrypt_reset_key_caches();
}

// Fox: synthetic passwords of users unlocked in this recovery session.
// A profile with a unified lock ("same as device screen lock", e.g. the
// private space) has a random password of its own that is stored
// encrypted under a Keystore key bound to the parent's gatekeeper SID.
// Opening that key needs an auth token from verifying the parent's SP
// handle, which needs the parent's raw SP - kept here after the parent
// was unlocked (see Decrypt_User_Unified_Profile()).
// unwrapSyntheticPasswordBlob() cannot tell a right SP from a wrong one
// (the GCM tag is not checked), so it only records a candidate; the
// candidate is kept once fscrypt accepted the key derived from it.
struct fox_sp_entry {
	int version = 0;
	std::vector<uint8_t> sp;
};
static std::map<userid_t, fox_sp_entry> fox_sp_cache;
static userid_t fox_sp_pending_user = (userid_t)-1;
static fox_sp_entry fox_sp_pending;

static void Fox_Wipe(std::vector<uint8_t>& v) {
	if (!v.empty())
		OPENSSL_cleanse(v.data(), v.size());
	v.clear();
}

static void Fox_SP_Remember_Candidate(userid_t user_id, int version, const unsigned char* sp, int sp_len) {
	Fox_Wipe(fox_sp_pending.sp);
	fox_sp_pending_user = (userid_t)-1;
	if (sp_len <= 0)
		return;
	fox_sp_pending.version = version;
	fox_sp_pending.sp.assign(sp, sp + sp_len);
	fox_sp_pending_user = user_id;
}

static void Fox_SP_Commit_Candidate(userid_t user_id, bool unlocked) {
	if (unlocked && fox_sp_pending_user == user_id && !fox_sp_pending.sp.empty()) {
		fox_sp_entry& e = fox_sp_cache[user_id];
		Fox_Wipe(e.sp);
		e.version = fox_sp_pending.version;
		e.sp = fox_sp_pending.sp;
	}
	Fox_Wipe(fox_sp_pending.sp);
	fox_sp_pending_user = (userid_t)-1;
}

// Crappy functions for debugging, please ignore unless you need to debug
// void output_hex(const std::string& in) {
// 	const char *buf = in.data();
// 	char hex[in.size() * 2 + 1];
// 	unsigned int index;
// 	for (index = 0; index < in.size(); index++)
// 		sprintf(&hex[2 * index], "%02X", buf[index]);
// }

// void output_hex(const char* buf, const int size) {
// 	char hex[size * 2 + 1];
// 	int index;
// 	for (index = 0; index < size; index++)
// 		sprintf(&hex[2 * index], "%02X", buf[index]);
// 	printf("%s", hex);
// }

// void output_hex(const unsigned char* buf, const int size) {
// 	char hex[size * 2 + 1];
// 	int index;
// 	for (index = 0; index < size; index++)
// 		sprintf(&hex[2 * index], "%02X", buf[index]);
// 	printf("%s", hex);
// }

// void output_hex(std::vector<uint8_t>* vec) {
// 	char hex[3];
// 	unsigned int index;
// 	for (index = 0; index < vec->size(); index++) {
// 		sprintf(&hex[0], "%02X", vec->at(index));
// 		printf("%s", hex);
// 	}
// }

/* This is the structure of the data in the password data (*.pwd) file which the structure can be found
 * https://android.googlesource.com/platform/frameworks/base/+/android-8.0.0_r23/services/core/java/com/android/server/locksettings/SyntheticPasswordManager.java#187 */
struct password_data_struct {
	int password_type;
	unsigned char scryptN;
	unsigned char scryptR;
	unsigned char scryptP;
	int salt_len;
	void* salt;
	int handle_len;
	void* password_handle;
};

bool Get_Spblob_Data(const std::string& spblob_path, const std::string& handle_str, const std::string& suffix, const std::string& tag, std::string *data) {
	bool found_file = false;
	std::string file = spblob_path + handle_str + suffix;
	if (android::vold::pathExists(file)) {
		if (!android::base::ReadFileToString(file, data)) {
			printf("Failed to read '%s'\n", file.c_str());
		} else
			found_file = true;
	} else {
		printf("trying to read %s_file data with leading 0\n", tag.c_str());
		std::vector<std::string> file_paths = {
			spblob_path + "0" + handle_str + suffix,
			spblob_path + "00" + handle_str + suffix
		};
		for (auto& file : file_paths) {
			if (!android::base::ReadFileToString(file, data)) {
				printf("Failed to read '%s'\n", file.c_str());
			} else {
				found_file = true;
				break;
			}
		}
	}
	return found_file;
}

/* C++ replacement for
 * https://android.googlesource.com/platform/frameworks/base/+/android-8.0.0_r23/services/core/java/com/android/server/locksettings/SyntheticPasswordManager.java#764 */
bool Get_Password_Data(const std::string& spblob_path, const std::string& handle_str, password_data_struct *pwd) {
	std::string pwd_data;
	if (!Get_Spblob_Data(spblob_path, handle_str, ".pwd", "password", &pwd_data))
		return false;
	// output_hex(pwd_data.data(), pwd_data.size());printf("\n");
	const int* intptr = (const int*)pwd_data.data();
	pwd->password_type = *intptr;
	endianswap(&pwd->password_type);
	//printf("password type %i\n", pwd->password_type); // 2 was PIN, 1 for pattern, 2 also for password, -1 for default password
	const unsigned char* byteptr = (const unsigned char*)pwd_data.data() + sizeof(int);
	pwd->scryptN = *byteptr;
	byteptr++;
	pwd->scryptR = *byteptr;
	byteptr++;
	pwd->scryptP = *byteptr;
	byteptr++;
	intptr = (const int*)byteptr;
	pwd->salt_len = *intptr;
	endianswap(&pwd->salt_len);
	if (pwd->salt_len != 0) {
		pwd->salt = malloc(pwd->salt_len);
		if (!pwd->salt) {
			printf("Get_Password_Data malloc salt\n");
			return false;
		}
		memcpy(pwd->salt, intptr + 1, pwd->salt_len);
		intptr++;
		byteptr = (const unsigned char*)intptr;
		byteptr += pwd->salt_len;
	} else {
		printf("Get_Password_Data salt_len is 0\n");
		return false;
	}
	intptr = (const int*)byteptr;
	pwd->handle_len = *intptr;
	endianswap(&pwd->handle_len);
	if (pwd->handle_len != 0) {
		pwd->password_handle = malloc(pwd->handle_len);
		if (!pwd->password_handle) {
			printf("Get_Password_Data malloc password_handle\n");
			return false;
		}
		memcpy(pwd->password_handle, intptr + 1, pwd->handle_len);
	} else {
		printf("Get_Password_Data handle_len is 0\n");
		// Not an error if using weaver
	}
	return true;
}

/* C++ replacement for
 * https://android.googlesource.com/platform/frameworks/base/+/android-8.0.0_r23/services/core/java/com/android/server/locksettings/SyntheticPasswordManager.java#765
 * called here
 * https://android.googlesource.com/platform/frameworks/base/+/android-8.0.0_r23/services/core/java/com/android/server/locksettings/SyntheticPasswordManager.java#1050 */
bool Get_Password_Token(const password_data_struct *pwd, const std::string& Password, unsigned char* password_token) {
	if (!password_token) {
		printf("password_token is null\n");
		return false;
	}
	unsigned int N = 1 << pwd->scryptN;
	unsigned int r = 1 << pwd->scryptR;
	unsigned int p = 1 << pwd->scryptP;
	//printf("N %i r %i p %i\n", N, r, p);
	int ret = crypto_scrypt(reinterpret_cast<const uint8_t*>(Password.data()), Password.size(),
                          reinterpret_cast<const uint8_t*>(pwd->salt), pwd->salt_len,
                          N, r, p,
                          password_token, 32);
	if (ret != 0) {
		printf("scrypt error\n");
		return false;
	}
	return true;
}

// Data structure for the *.weaver file, see Get_Weaver_Data below
struct weaver_data_struct {
	unsigned char version;
	int slot;
};

/* C++ replacement for
 * https://android.googlesource.com/platform/frameworks/base/+/android-8.0.0_r23/services/core/java/com/android/server/locksettings/SyntheticPasswordManager.java#501
 * called here
 * https://android.googlesource.com/platform/frameworks/base/+/android-8.0.0_r23/services/core/java/com/android/server/locksettings/SyntheticPasswordManager.java#768 */
bool Get_Weaver_Data(const std::string& spblob_path, const std::string& handle_str, weaver_data_struct *wd) {
	printf("Get_Weaver_Data\n");
	bool found_file = false;
	std::string weaver_data;
	std::string file = spblob_path + handle_str + ".weaver";
	if (android::vold::pathExists(file)) {
		if (!android::base::ReadFileToString(file, &weaver_data)) {
			printf("Failed to read '%s'\n", file.c_str());
		} else
			found_file = true;
	} else {
		printf("trying to read %s_file data with leading 0\n", file.c_str());
		std::vector<std::string> file_paths = {
			spblob_path + "0" + handle_str + ".weaver",
			spblob_path + "00" + handle_str + ".weaver"
		};
		for (auto& file : file_paths) {
			if (!android::base::ReadFileToString(file, &weaver_data)) {
				printf("Failed to read '%s'\n", file.c_str());
			} else {
				found_file = true;
				break;
			}
		}
	}
	if (found_file == false) {
		printf("Get_Weaver_Data: No weaver file found for %s\n", handle_str.c_str());
		return found_file;
	}
	if (weaver_data.size() < 5) {
		printf("Get_Weaver_Data: Invalid weaver file size %zu\n", weaver_data.size());
		return false;
	}
	const unsigned char* byteptr = (const unsigned char*)weaver_data.data();
	wd->version = byteptr[0];
	wd->slot = static_cast<int>(
			(static_cast<uint32_t>(byteptr[1]) << 24) |
			(static_cast<uint32_t>(byteptr[2]) << 16) |
			(static_cast<uint32_t>(byteptr[3]) << 8) |
			static_cast<uint32_t>(byteptr[4]));
	return found_file;
}

namespace android {

/* These next 2 functions try to get the keystore service 50 times because
 * the keystore is not always ready when TWRP boots */
android::sp<IBinder> getKeystoreBinder() {
	android::sp<IServiceManager> sm = android::defaultServiceManager();
    return sm->getService(String16("android.security.keystore"));
}

android::sp<IBinder> getKeystoreBinderRetry() {
	printf("Starting keystore...\n");
    property_set("ctl.start", "keystore");
	int retry_count = 50;
	android::sp<IBinder> binder = getKeystoreBinder();
	while (binder == NULL && retry_count) {
		printf("Waiting for keystore service... %i\n", retry_count--);
		sleep(1);
		binder = getKeystoreBinder();
	}
	return binder;
}

namespace keystore {

#define SYNTHETIC_PASSWORD_VERSION_V1 1
#define SYNTHETIC_PASSWORD_VERSION_V2 2
#define SYNTHETIC_PASSWORD_VERSION_V3 3
#define SYNTHETIC_PASSWORD_VERSION_V4 4
#define SYNTHETIC_PASSWORD_PASSWORD_BASED 0
#define SYNTHETIC_PASSWORD_KEY_PREFIX "USRSKEY_synthetic_password_"
#define USR_PRIVATE_KEY_PREFIX "USRPKEY_synthetic_password_"
#define PASSWORD_TOKEN_SIZE 32
#define GK_ERROR *gkResponse = GKResponse::error(), Status::ok()

	ks2::KeyDescriptor keyDescriptor(const std::string& alias) {
		return {
			.domain = ks2::Domain::SELINUX,
			.nspace = NAMESPACE_LOCKSETTINGS,
			.alias = alias,
			.blob = {},
		};
	}

	int unwrapError(const ndk::ScopedAStatus& status) {
		if (status.isOk()) return 0;
		if (status.getExceptionCode() == EX_SERVICE_SPECIFIC) {
			return status.getServiceSpecificError();
		} else {
			return static_cast<int>(ks2::ResponseCode::SYSTEM_ERROR);
		}
	}

	void copySqliteDb() {
		std::string keystore_path = "/tmp/misc/keystore/";
		std::string dst = keystore_path + "persistent.sqlite";
		std::string src = "/data/misc/keystore/persistent.sqlite";
		std::ifstream srcif(src.c_str(), std::ios::binary);
		std::ofstream dstof(dst.c_str(), std::ios::binary);
		printf("copying '%s' to '%s'\n", src.c_str(), dst.c_str());
		dstof << srcif.rdbuf();
		srcif.close();
		dstof.close();
	}

	/* C++ replacement for function of the same name
	* https://android.googlesource.com/platform/frameworks/base/+/android-8.0.0_r23/services/core/java/com/android/server/locksettings/SyntheticPasswordManager.java#867
	* returning an empty string indicates an error */
	std::string unwrapSyntheticPasswordBlob(const std::string& spblob_path, const std::string& handle_str, const userid_t user_id,
		const void* application_id, const size_t application_id_size, uint32_t auth_token_len) {
		printf("Attempting to unwrap synthetic password blob\n");
		std::string disk_decryption_secret_key = "";

		android::ProcessState::self()->startThreadPool();

		// Read the data from the .spblob file per: https://android.googlesource.com/platform/frameworks/base/+/android-8.0.0_r23/services/core/java/com/android/server/locksettings/SyntheticPasswordManager.java#869
		std::string spblob_data;
		if (!Get_Spblob_Data(spblob_path, handle_str, ".spblob", "spblob", &spblob_data))
			return disk_decryption_secret_key;
		unsigned char* byteptr = (unsigned char*)spblob_data.data();
		if (*byteptr != SYNTHETIC_PASSWORD_VERSION_V2 && *byteptr != SYNTHETIC_PASSWORD_VERSION_V1
				&& *byteptr != SYNTHETIC_PASSWORD_VERSION_V3
				&& *byteptr != SYNTHETIC_PASSWORD_VERSION_V4) {
			printf("Unsupported synthetic password version %i\n", *byteptr);
			return disk_decryption_secret_key;
		}
		const unsigned char* synthetic_password_version = byteptr;
		byteptr++;
		if (*byteptr != SYNTHETIC_PASSWORD_PASSWORD_BASED) {
			printf("spblob data is not SYNTHETIC_PASSWORD_PASSWORD_BASED\n");
			return disk_decryption_secret_key;
		}
		byteptr++; // Now we're pointing to the blob data itself
		if (*synthetic_password_version == SYNTHETIC_PASSWORD_VERSION_V2
				|| *synthetic_password_version == SYNTHETIC_PASSWORD_VERSION_V3
				|| *synthetic_password_version == SYNTHETIC_PASSWORD_VERSION_V4) {
			printf("spblob v%u\n", *synthetic_password_version);
			/* Version 2 / 3 of the spblob is basically the same as version 1, but the order of getting the intermediate key and disk decryption key have been flip-flopped
			* as seen in https://android.googlesource.com/platform/frameworks/base/+/5025791ac6d1538224e19189397de8d71dcb1a12
			*/
			/* First decrypt call found in
			* https://android.googlesource.com/platform/frameworks/base/+/android-8.1.0_r18/services/core/java/com/android/server/locksettings/SyntheticPasswordCrypto.java#135
			* We will use https://android.googlesource.com/platform/frameworks/base/+/android-8.0.0_r23/keystore/java/android/security/keystore/AndroidKeyStoreCipherSpiBase.java
			* and https://android.googlesource.com/platform/frameworks/base/+/android-8.0.0_r23/keystore/java/android/security/keystore/AndroidKeyStoreAuthenticatedAESCipherSpi.java
			* First we set some algorithm parameters as seen in two places:
			* https://android.googlesource.com/platform/frameworks/base/+/android-8.0.0_r23/keystore/java/android/security/keystore/AndroidKeyStoreAuthenticatedAESCipherSpi.java#297
			* https://android.googlesource.com/platform/frameworks/base/+/android-8.0.0_r23/keystore/java/android/security/keystore/AndroidKeyStoreAuthenticatedAESCipherSpi.java#216 */
			// When using secdis (aka not weaver) you must supply an auth token to the keystore prior to the begin operation
			int32_t ret;
			size_t maclen = 128;
			unsigned char* iv = (unsigned char*)byteptr; // The IV is the first 12 bytes of the spblob
			::keystore::hidl_vec<uint8_t> iv_hidlvec;
			iv_hidlvec.setToExternal((unsigned char*)byteptr, 12);
			// printf("iv: "); output_hex((const unsigned char*)iv, 12); printf("\n");

			KeystoreInfo keystore_info;
			std::string handle = keystore_info.getHandle(user_id);
			std::string keystore_alias = keystore_info.getAlias(handle);
			int32_t error_code;
			unsigned char* cipher_text = (unsigned char*)byteptr + 12; // The cipher text comes immediately after the IV
			std::string cipher_text_str(byteptr, byteptr + spblob_data.size() - 14);
			::keystore::hidl_vec<uint8_t> cipher_text_hidlvec;

			cipher_text_hidlvec.setToExternal(cipher_text, spblob_data.size() - 14 /* 1 each for version and SYNTHETIC_PASSWORD_PASSWORD_BASED and 12 for the iv */);
			auto begin_params = keymint::AuthorizationSetBuilder()
				.Authorization(keymint::TAG_ALGORITHM, ::keymint::Algorithm::AES)
				.Authorization(::keymint::TAG_BLOCK_MODE, ::keymint::BlockMode::GCM)
				.Padding(::keymint::PaddingMode::NONE)
				.Authorization(keymint::TAG_PURPOSE, keymint::KeyPurpose::DECRYPT)
				.Authorization(::keymint::TAG_NONCE, iv_hidlvec)
				.Authorization(::keymint::TAG_MAC_LENGTH, maclen);

			ks2::KeyEntryResponse keyEntryResponse;
			::ndk::SpAIBinder keystoreBinder(AServiceManager_checkService("android.system.keystore2.IKeystoreService/default"));
			auto keystore = ks2::IKeystoreService::fromBinder(keystoreBinder);
			auto rc = keystore->getKeyEntry(keyDescriptor(keystore_alias), &keyEntryResponse);
			if (!rc.isOk()) {
				auto error = unwrapError(rc);
				if (ks2::ResponseCode(error) == ks2::ResponseCode::KEY_NOT_FOUND) {
					printf("key not found\n");
				} else {
					printf("Failed to get key entry: %s\n", rc.getDescription().c_str());
				}
				return disk_decryption_secret_key;
			}
			std::variant<int, ks2::KeyEntryResponse> response = keyEntryResponse;
			auto keyResponse = std::get<ks2::KeyEntryResponse>(response);
			ks2::CreateOperationResponse encOperationResponse;
			auto begin_rc = keyResponse.iSecurityLevel->createOperation(
				keyResponse.metadata.key, begin_params.vector_data(), true,
				&encOperationResponse);
			if (!begin_rc.isOk()) {
				printf("Begin Operation failed\n");
				return disk_decryption_secret_key;
			}
			std::optional<std::vector<uint8_t>> optPlaintext;

			begin_rc = encOperationResponse.iOperation->finish(cipher_text_hidlvec, {}, &optPlaintext);
			if (!begin_rc.isOk()) {
				printf("finish reponse failed");
				return disk_decryption_secret_key;
			}

			size_t keystore_result_size = optPlaintext->size();
			unsigned char* keystore_result = (unsigned char*)malloc(keystore_result_size);
			if (!keystore_result) {
				printf("malloc on keystore_result\n");
				return disk_decryption_secret_key;
			}
			memcpy(keystore_result, &optPlaintext->front(), keystore_result_size);

			const unsigned char* intermediate_iv = keystore_result;
			// printf("intermediate_iv: "); output_hex((const unsigned char*)intermediate_iv, 12); printf("\n");
			const unsigned char* intermediate_cipher_text = (const unsigned char*)keystore_result + 12; // The cipher text comes immediately after the IV
			int cipher_size = keystore_result_size - 12;
			// First we personalize as seen https://android.googlesource.com/platform/frameworks/base/+/android-8.0.0_r23/services/core/java/com/android/server/locksettings/SyntheticPasswordCrypto.java#102
			void* personalized_application_id = PersonalizedHashBinary(PERSONALISATION_APPLICATION_ID, (const char*)application_id, application_id_size);
			if (!personalized_application_id) {
				printf("Unable to obtain personalized_application_id\n");
				return disk_decryption_secret_key;
			}
			// printf("personalized application id: "); output_hex((unsigned char*)personalized_application_id, SHA512_DIGEST_LENGTH); printf("\n");
			// Now we'll decrypt using openssl AES/GCM/NoPadding
			OpenSSL_add_all_ciphers();
			int actual_size=0, final_size=0;
			EVP_CIPHER_CTX *d_ctx = EVP_CIPHER_CTX_new();
			const unsigned char* key = (const unsigned char*)personalized_application_id; // The key is the now personalized copy of the application ID
			// printf("key: "); output_hex((const unsigned char*)key, 32); printf("\n");
			EVP_DecryptInit(d_ctx, EVP_aes_256_gcm(), key, intermediate_iv);
			unsigned char* secret_key = (unsigned char*)malloc(cipher_size);
			if (!secret_key) {
				printf("malloc failure on secret key\n");
				return disk_decryption_secret_key;
			}
			EVP_DecryptUpdate(d_ctx, secret_key, &actual_size, intermediate_cipher_text, cipher_size);
			unsigned char tag[AES_BLOCK_SIZE];
			EVP_CIPHER_CTX_ctrl(d_ctx, EVP_CTRL_GCM_SET_TAG, 16, tag);
			int gcm_ok = EVP_DecryptFinal_ex(d_ctx, secret_key + actual_size, &final_size);
			(void)gcm_ok;
			EVP_CIPHER_CTX_free(d_ctx);
			free(personalized_application_id);
			free(keystore_result);
			int secret_key_real_size = actual_size - 16;
			Fox_SP_Remember_Candidate(user_id, *synthetic_password_version, secret_key, secret_key_real_size);
			if (*synthetic_password_version == SYNTHETIC_PASSWORD_VERSION_V4) {
				// V4 (Android 17): same blob layers as V3 (keystore AES-GCM,
				// then openssl AES-GCM under the personalized application-id),
				// but the final KDF is SP800-108 with HMAC-SHA512 PRF
				// instead of HMAC-SHA256.
				auto hex_of = [](const unsigned char* b, int n) {
					std::string h;
					char tmp[3];
					for (int i = 0; i < n; i++) {
						snprintf(tmp, sizeof(tmp), "%02x", b[i]);
						h += tmp;
					}
					return h;
				};
				auto try_key = [&](const char* nm, const std::string& k) -> bool {
					if (k.empty()) return false;
					if (fscrypt_unlock_ce_storage(user_id, k)) {
						printf("[OFOX] v4 KDF %s OK\n", nm);
						disk_decryption_secret_key = k;
						return true;
					}
					return false;
				};
				// SP800-108 counter mode, HMAC-SHA512 PRF, L=256 (32 bytes).
				{
					HMAC_CTX ctx;
					HMAC_CTX_init(&ctx);
					HMAC_Init_ex(&ctx, secret_key, secret_key_real_size,
							EVP_sha512(), NULL);
					unsigned int counter = 1;
					endianswap(&counter);
					HMAC_Update(&ctx, (const unsigned char*)&counter, 4);
					HMAC_Update(&ctx, (const unsigned char*)PERSONALIZATION_FBE_KEY,
							strlen(PERSONALIZATION_FBE_KEY));
					const unsigned char divider = 0;
					HMAC_Update(&ctx, &divider, 1);
					HMAC_Update(&ctx, (const unsigned char*)PERSONALISATION_CONTEXT,
							strlen(PERSONALISATION_CONTEXT));
					unsigned int ctxdis = strlen(PERSONALISATION_CONTEXT) * 8;
					endianswap(&ctxdis);
					HMAC_Update(&ctx, (const unsigned char*)&ctxdis, 4);
					unsigned int finalValue = 256;
					endianswap(&finalValue);
					HMAC_Update(&ctx, (const unsigned char*)&finalValue, 4);
					unsigned char out64[SHA512_DIGEST_LENGTH];
					unsigned int out_size = 0;
					HMAC_Final(&ctx, out64, &out_size);
					unsigned char first32[32];
					memcpy(first32, out64, 32);
					if (try_key("SP800-SHA512", hex_of(first32, 32))) {
						free(secret_key);
						return disk_decryption_secret_key;
					}
				}
				// Research fallback: KDF playground via fox_fbe_kdf driven
				// by /tmp/fox_kdf.conf (adb-pushable, no rebuilds), then
				// /system/etc/fox_kdf.conf.
				{
					auto run_kdf = [&](const char* expr,
							const std::string& shex) -> std::string {
						int fds[2];
						if (pipe(fds) != 0) return std::string();
						pid_t pid = fork();
						if (pid < 0) {
							close(fds[0]);
							close(fds[1]);
							return std::string();
						}
						if (pid == 0) {
							dup2(fds[1], STDOUT_FILENO);
							close(fds[0]);
							close(fds[1]);
							execl("/system/bin/fox_fbe_kdf", "fox_fbe_kdf",
									shex.c_str(), expr, nullptr);
							_exit(127);
						}
						close(fds[1]);
						std::string out;
						char buf[256];
						ssize_t r;
						while ((r = read(fds[0], buf, sizeof(buf))) > 0)
							out.append(buf, (size_t)r);
						close(fds[0]);
						int st = 0;
						waitpid(pid, &st, 0);
						if (!WIFEXITED(st) || WEXITSTATUS(st) != 0)
							return std::string();
						while (!out.empty() && (out.back() == '\n' || out.back() == '\r'
								|| out.back() == ' ' || out.back() == '\t'))
							out.pop_back();
						if (out.size() < 2 || (out.size() & 1)) return std::string();
						for (char c : out) {
							if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')
									|| (c >= 'A' && c <= 'F')))
								return std::string();
						}
						return out;
					};
					std::string shex = hex_of(secret_key, secret_key_real_size);
					std::vector<std::string> exprs;
					const char* confs[2] = {"/tmp/fox_kdf.conf", "/system/etc/fox_kdf.conf"};
					for (int ci = 0; ci < 2 && exprs.empty(); ci++) {
						FILE* f = fopen(confs[ci], "r");
						if (!f) continue;
						char line[512];
						while (fgets(line, sizeof(line), f)) {
							std::string e = line;
							while (!e.empty() && (e.back() == '\n' || e.back() == '\r'
									|| e.back() == ' ' || e.back() == '\t'))
								e.pop_back();
							size_t s = 0;
							while (s < e.size() && (e[s] == ' ' || e[s] == '\t')) s++;
							e = e.substr(s);
							if (e.empty() || e[0] == '#') continue;
							if (exprs.size() >= 32) break;
							exprs.push_back(e);
						}
						fclose(f);
						if (!exprs.empty())
							printf("[OFOX] v4 playground %s (%zu exprs)\n", confs[ci], exprs.size());
					}
					for (auto& e : exprs) {
						std::string cand = run_kdf(e.c_str(), shex);
						if (cand.empty()) continue;
						if (try_key(e.c_str(), cand)) {
							free(secret_key);
							return disk_decryption_secret_key;
						}
					}
				}
			} else if (*synthetic_password_version == SYNTHETIC_PASSWORD_VERSION_V3) {
				// V3 uses SP800 instead of SHA512
				disk_decryption_secret_key = PersonalizedHashSP800(PERSONALIZATION_FBE_KEY, PERSONALISATION_CONTEXT, (const char*)secret_key, secret_key_real_size);
			} else {
				disk_decryption_secret_key = PersonalizedHash(PERSONALIZATION_FBE_KEY, (const char*)secret_key, secret_key_real_size);
			}
			// printf("disk_decryption_secret_key: '%s'\n", disk_decryption_secret_key.c_str());
			free(secret_key);
			return disk_decryption_secret_key;
		}
		return disk_decryption_secret_key;
	}
}
// /* C++ replacement for
//  * https://android.googlesource.com/platform/frameworks/base/+/android-8.0.0_r23/services/core/java/com/android/server/locksettings/SyntheticPasswordManager.java#992
//  * called here
//  * https://android.googlesource.com/platform/frameworks/base/+/android-8.0.0_r23/services/core/java/com/android/server/locksettings/SyntheticPasswordManager.java#813 */
bool Get_Secdis(const std::string& spblob_path, const std::string& handle_str, std::string& secdis_data) {
	return Get_Spblob_Data(spblob_path, handle_str, ".secdis", "secdis", &secdis_data);
	// output_hex(secdis_data.data(), secdis_data.size());printf("\n");
}

// // C++ replacement for https://android.googlesource.com/platform/frameworks/base/+/android-8.0.0_r23/services/core/java/com/android/server/locksettings/SyntheticPasswordManager.java#1033
userid_t fakeUid(const userid_t uid) {
    return 100000 + uid;
}

bool Is_Weaver(const std::string& spblob_path, const std::string& handle_str) {
	printf("Is_Weaver (handle='%s')\n", handle_str.c_str());
	struct stat st;
	std::vector<std::string> weaver_file_paths = {
		spblob_path + handle_str + ".weaver",
		spblob_path + "0" + handle_str + ".weaver",
		spblob_path + "00" + handle_str + ".weaver"
	};
    for (auto& weaver_file : weaver_file_paths) {
		if (stat(weaver_file.c_str(), &st) == 0) {
			printf("Is_Weaver: matched %s\n", weaver_file.c_str());
			return true;
			break;
		}
	}
	printf("Is_Weaver: no .weaver file under %s, secdis path\n", spblob_path.c_str());
	return false;
}

bool Free_Return(bool retval, void* weaver_key, password_data_struct* pwd) {
	printf("Free_Return\n");
	if (weaver_key)
		free(weaver_key);
	if (pwd->salt)
		free(pwd->salt);
	if (pwd->password_handle)
		free(pwd->password_handle);
	return retval;
}

bool Decrypt_CE_storage(const userid_t user_id, const std::string& secret) {
	printf("Attempting to unlock user storage\n");
	int flags = android::os::IVold::STORAGE_FLAG_CE;
	if (!fscrypt_unlock_ce_storage(user_id, secret)) {
		printf("fscrypt_unlock_ce_storage returned fail\n");
		return false;
	}
	printf("Attempting to prepare user storage\n");
	if (!fscrypt_prepare_user_storage("", user_id, flags)) {
		printf("failed to fscrypt_prepare_user_storage\n");
		return false;
	}
	printf("User %i Decrypted Successfully!\n", user_id);
	return true;
}

// /* Decrypt_User_Synth_Pass is the TWRP C++ equivalent to spBasedDoVerifyCredential
//  * https://android.googlesource.com/platform/frameworks/base/+/android-8.0.0_r23/services/core/java/com/android/server/locksettings/LockSettingsService.java#1998 */
bool Decrypt_User_Synth_Pass(const userid_t user_id, const std::string& Password) {
	printf("Attempting to decrypt user's synthetic password\n");
	bool retval = false;
	void* weaver_key = NULL;
	password_data_struct pwd;
	pwd.salt = NULL;
	pwd.salt_len = 0;
	pwd.password_handle = NULL;
	pwd.handle_len = 0;
	char application_id[PASSWORD_TOKEN_SIZE + SHA512_DIGEST_LENGTH];
	uint32_t auth_token_len = 0;
	std::string secret; // this will be the disk decryption key that is sent to vold
	int token = 0; // there is no token used for this kind of decrypt, key escrow is handled by weaver
	char spblob_path_char[PATH_MAX];
	sprintf(spblob_path_char, "/data/system_de/%d/spblob/", user_id);
	std::string spblob_path = spblob_path_char;
	long handle = 0;
	// Get the handle: https://android.googlesource.com/platform/frameworks/base/+/android-8.0.0_r23/services/core/java/com/android/server/locksettings/LockSettingsService.java#2017
	KeystoreInfo keystore_info;
	std::string handle_str = keystore_info.getHandle(user_id);
	// Now we begin driving unwrapPasswordBasedSyntheticPassword from: https://android.googlesource.com/platform/frameworks/base/+/android-8.0.0_r23/services/core/java/com/android/server/locksettings/SyntheticPasswordManager.java#758
	// First we read the password data which contains scrypt parameters
	// printf("pwd N %i R %i P %i salt ", pwd.scryptN, pwd.scryptR, pwd.scryptP); output_hex((char*)pwd.salt, pwd.salt_len); printf("\n");
	// printf("Password: '%s'\n", Password.c_str());
	// The password token is the password scrypted with the parameters from the password data file
	unsigned char password_token[PASSWORD_TOKEN_SIZE];
	if (Password != "!") {
		if (!Get_Password_Data(spblob_path, handle_str, &pwd)) {
			printf("Failed to Get_Password_Data\n");
			return Free_Return(retval, weaver_key, &pwd);
		}
		printf("fscrypt::GetPassword_Token\n");
		if (!Get_Password_Token(&pwd, Password, &password_token[0])) {
			printf("Failed to Get_Password_Token\n");
			return Free_Return(retval, weaver_key, &pwd);
		}
	} else {
		android::keystore::copySqliteDb(); // early copy db for keystore
		std::string defpassword = "default-password";
		memcpy(password_token, defpassword.data(), defpassword.length());
	}
	// output_hex(&password_token[0], PASSWORD_TOKEN_SIZE);printf("\n");
	if (Is_Weaver(spblob_path, handle_str)) {
		printf("using weaver\n");
		// BEGIN PIXEL 2 WEAVER
		// Get the weaver data from the .weaver file which tells us which slot to use when we ask weaver for the escrowed key
		// https://android.googlesource.com/platform/frameworks/base/+/android-8.0.0_r23/services/core/java/com/android/server/locksettings/SyntheticPasswordManager.java#768
		weaver_data_struct wd;
		if (!Get_Weaver_Data(spblob_path, handle_str, &wd)) {
			printf("Failed to get weaver data\n");
			return Free_Return(retval, weaver_key, &pwd);
		}
		// The weaver key is the the password token prefixed with "weaver-key" padded to 128 with nulls with the password token appended then SHA512
		// https://android.googlesource.com/platform/frameworks/base/+/android-8.0.0_r23/services/core/java/com/android/server/locksettings/SyntheticPasswordManager.java#1059
		weaver_key = PersonalizedHashBinary(PERSONALISATION_WEAVER_KEY, (char*)&password_token[0], PASSWORD_TOKEN_SIZE);
		if (!weaver_key) {
			printf("malloc error getting weaver_key\n");
			return Free_Return(retval, weaver_key, &pwd);
		}
		// Now we start driving weaverVerify: https://android.googlesource.com/platform/frameworks/base/+/android-8.0.0_r23/services/core/java/com/android/server/locksettings/SyntheticPasswordManager.java#343
		// Called from https://android.googlesource.com/platform/frameworks/base/+/android-8.0.0_r23/services/core/java/com/android/server/locksettings/SyntheticPasswordManager.java#776
		android::vold::Weaver weaver;
		if (!weaver) {
			printf("Failed to get weaver service\n");
			return Free_Return(retval, weaver_key, &pwd);
		}
		// Get the key size from weaver service
		uint32_t weaver_key_size = 0;
		if (!weaver.GetKeySize(&weaver_key_size)) {
			printf("Failed to get weaver key size\n");
			return Free_Return(retval, weaver_key, &pwd);
		} else {
			printf("weaver key size is %u\n", weaver_key_size);
		}
		// printf("weaver key: "); output_hex((unsigned char*)weaver_key, weaver_key_size); printf("\n");
		// Send the slot from the .weaver file, the computed weaver key, and get the escrowed key data
		std::vector<uint8_t> weaver_payload;
		// TODO: we should return more information about the status including time delays before the next retry
		// Fox: one automatic retry on transient failure. The first Trusty
		// op after idle can fail (kmr_hal DeviceBegin -62 noise) while a
		// retry seconds later succeeds; failing the whole PIN attempt on
		// that instead forces the user through pass_error for nothing.
		if (!weaver.WeaverVerify(wd.slot, weaver_key, &weaver_payload)) {
			printf("weaver verify attempt 1 failed (slot %u), retrying once after 2s\n", wd.slot);
			sleep(2);
			if (!weaver.WeaverVerify(wd.slot, weaver_key, &weaver_payload)) {
				printf("failed to weaver verify (both attempts)\n");
				return Free_Return(retval, weaver_key, &pwd);
			}
			printf("weaver verify succeeded on retry\n");
		}
		// printf("weaver payload: "); output_hex(&weaver_payload); printf("\n");
		// Done with weaverVerify
		// Now we will compute the application ID
		// https://android.googlesource.com/platform/frameworks/base/+/android-8.0.0_r23/services/core/java/com/android/server/locksettings/SyntheticPasswordManager.java#964
		// Called from https://android.googlesource.com/platform/frameworks/base/+/android-8.0.0_r23/services/core/java/com/android/server/locksettings/SyntheticPasswordManager.java#780
		// The escrowed weaver key data is prefixed with "weaver-pwd" padded to 128 with nulls with the weaver payload appended then SHA512
		void* weaver_secret = PersonalizedHashBinary(PERSONALISATION_WEAVER_PASSWORD, (const char*)weaver_payload.data(), weaver_payload.size());
		// printf("weaver secret: "); output_hex((unsigned char*)weaver_secret, SHA512_DIGEST_LENGTH); printf("\n");
		// The application ID is the password token and weaver secret appended to each other
		memcpy((void*)&application_id[0], (void*)&password_token[0], PASSWORD_TOKEN_SIZE);
		memcpy((void*)&application_id[PASSWORD_TOKEN_SIZE], weaver_secret, SHA512_DIGEST_LENGTH);
		// printf("application ID: "); output_hex((unsigned char*)application_id, PASSWORD_TOKEN_SIZE + SHA512_DIGEST_LENGTH); printf("\n");
		// END PIXEL 2 WEAVER
	} else {
		printf("using secdis to decrypt spblob\n");
		std::string secdis_data;
		if (!Get_Secdis(spblob_path, handle_str, secdis_data)) {
			printf("Failed to get secdis data\n");
			return Free_Return(retval, weaver_key, &pwd);
		}
		void* secdiscardable = PersonalizedHashBinary(PERSONALISATION_SECDISCARDABLE, (char*)secdis_data.data(), secdis_data.size());
		if (!secdiscardable) {
			printf("malloc error getting secdiscardable\n");
			return Free_Return(retval, weaver_key, &pwd);
		}
		memcpy((void*)&application_id[0], (void*)&password_token[0], PASSWORD_TOKEN_SIZE);
		memcpy((void*)&application_id[PASSWORD_TOKEN_SIZE], secdiscardable, SHA512_DIGEST_LENGTH);
		if (Password != "!") {
			int ret = -1;
			bool request_reenroll = false;
			std::shared_ptr<AidlIGatekeeper> aidl_gk_device;
			// HIDL gatekeeper service.
			android::sp<android::hardware::gatekeeper::V1_0::IGatekeeper> gk_device;
			constexpr const char gatekeeperServiceName[] = "android.hardware.gatekeeper.IGatekeeper/default";
			if (AServiceManager_isDeclared(gatekeeperServiceName)) {
				::ndk::SpAIBinder ks2Binder(AServiceManager_waitForService(gatekeeperServiceName));
				aidl_gk_device = AidlIGatekeeper::fromBinder(ks2Binder);
			}
			if (!aidl_gk_device) {
				gk_device = ::android::hardware::gatekeeper::V1_0::IGatekeeper::getService();
			}

			if (!aidl_gk_device && !gk_device) {
				printf("failed to get gatekeeper service\n");
				return Free_Return(retval, weaver_key, &pwd);
			}

			GKResponse gkResponse;
			if (aidl_gk_device) {
				if (pwd.handle_len <= 0) {
					printf("no password handle supplied\n");
					return Free_Return(retval, weaver_key, &pwd);
				}
				android::hardware::hidl_vec<uint8_t> pwd_handle_hidl;
				pwd_handle_hidl.setToExternal(const_cast<uint8_t *>((const uint8_t *)pwd.password_handle), pwd.handle_len);
				void* gk_pwd_token = PersonalizedHashBinary(PERSONALIZATION_USER_GK_AUTH, (char*)&password_token[0], PASSWORD_TOKEN_SIZE);
				if (!gk_pwd_token) {
					printf("malloc error getting gatekeeper_key\n");
					return Free_Return(retval, weaver_key, &pwd);
				}
				android::hardware::hidl_vec<uint8_t> gk_pwd_token_hidl;
				gk_pwd_token_hidl.setToExternal(const_cast<uint8_t *>((const uint8_t *)gk_pwd_token), SHA512_DIGEST_LENGTH);
				AidlGatekeeperVerifyResp rsp;
				auto result = aidl_gk_device->verify(fakeUid(user_id), 0 /* challenge */, pwd_handle_hidl, gk_pwd_token_hidl, &rsp);
				free(gk_pwd_token);

				if (rsp.statusCode >= AidlIGatekeeper::STATUS_OK) {
					// Serialize HardwareAuthToken to a vector as hw_auth_token_t.
					printf("GateKeeper status ok\n");
					gkResponse = GKResponse::ok(authToken2AidlVec(rsp.hardwareAuthToken));
				} else if (rsp.statusCode == AidlIGatekeeper::ERROR_RETRY_TIMEOUT) {
					printf("GateKeeper response timeout\n");
					gkResponse = GKResponse::retry(rsp.timeoutMs);
					return Free_Return(retval, weaver_key, &pwd);
				} else {
					gkResponse = GKResponse::error();
					printf("gatekeeper verification failed\n");
					return Free_Return(retval, weaver_key, &pwd);
				}
			}
                        else if (gk_device) {
				if (pwd.handle_len <= 0) {
					printf("no password handle supplied\n");
					return Free_Return(retval, weaver_key, &pwd);
				}
				android::hardware::hidl_vec<uint8_t> pwd_handle_hidl;
				pwd_handle_hidl.setToExternal(const_cast<uint8_t *>((const uint8_t *)pwd.password_handle), pwd.handle_len);
				void* gk_pwd_token = PersonalizedHashBinary(PERSONALIZATION_USER_GK_AUTH, (char*)&password_token[0], PASSWORD_TOKEN_SIZE);
				if (!gk_pwd_token) {
					printf("malloc error getting gatekeeper_key\n");
					return Free_Return(retval, weaver_key, &pwd);
				}
				android::hardware::hidl_vec<uint8_t> gk_pwd_token_hidl;
				gk_pwd_token_hidl.setToExternal(const_cast<uint8_t *>((const uint8_t *)gk_pwd_token), SHA512_DIGEST_LENGTH);
				android::hardware::Return<void> hwRet =
					gk_device->verify(fakeUid(user_id), 0 /* challenge */,
									  pwd_handle_hidl,
									  gk_pwd_token_hidl,
									  [&gkResponse]
										// []
										(const android::hardware::gatekeeper::V1_0::GatekeeperResponse &rsp) {
											// ret = static_cast<int>(rsp.code); // propagate errors
											if (rsp.code >= android::hardware::gatekeeper::V1_0::GatekeeperStatusCode::STATUS_OK) {
												printf("GateKeeper status ok\n");
												gkResponse = GKResponse::ok({rsp.data.begin(), rsp.data.end()});
											}
											else {
												if (rsp.code == android::hardware::gatekeeper::V1_0::GatekeeperStatusCode::ERROR_RETRY_TIMEOUT) {
													printf("GateKeeper response timeout\n");
													gkResponse = GKResponse::retry(rsp.timeout);
												} else {
													printf("GateKeeper response error\n");
													gkResponse = GKResponse::error();
												}
											}
										}
									);
				free(gk_pwd_token);
				if (!hwRet.isOk()) {
					printf("gatekeeper verification failed\n");
					return Free_Return(retval, weaver_key, &pwd);
				}
			}
			if (gkResponse.response_code() == GKResponseCode::OK) {
				if (gkResponse.payload().size() != 0) {
					const hw_auth_token_t* hwAuthToken =
						reinterpret_cast<const hw_auth_token_t*>(gkResponse.payload().data());
					HardwareAuthToken authToken;
					authToken.timestamp.milliSeconds = betoh64(hwAuthToken->timestamp);
					authToken.challenge = hwAuthToken->challenge;
					authToken.userId = hwAuthToken->user_id;
					authToken.authenticatorId = hwAuthToken->authenticator_id;
					authToken.authenticatorType = static_cast<HardwareAuthenticatorType>(
							betoh32(hwAuthToken->authenticator_type));
					authToken.mac.assign(&hwAuthToken->hmac[0], &hwAuthToken->hmac[32]);
					AIBinder* authzAIBinder = AServiceManager_getService("android.security.authorization");
					::ndk::SpAIBinder binder(authzAIBinder);
					auto service = aidl::android::security::authorization::IKeystoreAuthorization::fromBinder(binder);
					if (service == NULL) {
						printf("error: could not connect to keystore service\n");
						ALOGE("error: could not connect to keystore service\n");
					}
					auto binder_result = service->addAuthToken(authToken);
				}
			}

		}
	}
	// Now we will handle https://android.googlesource.com/platform/frameworks/base/+/android-8.0.0_r23/services/core/java/com/android/server/locksettings/SyntheticPasswordManager.java#816
	// Plus we will include the last bit that computes the disk decrypt key found in:
	// https://android.googlesource.com/platform/frameworks/base/+/android-8.0.0_r23/services/core/java/com/android/server/locksettings/SyntheticPasswordManager.java#153
	secret = android::keystore::unwrapSyntheticPasswordBlob(spblob_path, handle_str, user_id, (const void*)&application_id[0], 
		PASSWORD_TOKEN_SIZE + SHA512_DIGEST_LENGTH, auth_token_len);
	if (!secret.size()) {
		printf("failed to unwrapSyntheticPasswordBlob\n");
		return Free_Return(retval, weaver_key, &pwd);
	}

	if (!Decrypt_CE_storage(user_id, secret)) {
		Fox_SP_Commit_Candidate(user_id, false);
		return Free_Return(retval, weaver_key, &pwd);
	}
	Fox_SP_Commit_Candidate(user_id, true);

	retval = true;
	return Free_Return(retval, weaver_key, &pwd);
}

/* Fox: profiles with a unified lock (Settings -> private space -> "Same as
 * device screen lock", or a work profile without its own challenge).
 *
 * Android gives such a profile a random 80-char password of its own
 * (LockSettingsService.generateRandomProfilePassword) and stores it in
 * /data/system/users/<id>/gatekeeper.profile.key as IV(12) + AES-GCM
 * ciphertext. The AES key is the Keystore key
 * "profile_key_name_decrypt_<id>" (locksettings namespace 103), created
 * with setUserAuthenticationRequired(true), setBoundToSpecificSecureUserId(
 * parent SID) and a 30 s validity (LockSettingsService.tieProfileLockToParent).
 * So the parent's password never opens the profile directly: the parent's
 * SP handle has to be verified by gatekeeper first, which yields the auth
 * token that Keystore wants for that key.
 *
 * Recovery has no gatekeeper HAL (weaver devices never needed one for
 * user 0), so the Trusty gatekeeper TA is called directly over tipc, the
 * same way the HAL does (system/core/trusty/gatekeeper). */

#define FOX_TIPC_IOC_CONNECT _IOW('r', 0x80, char*)
#define FOX_GK_PORT "com.android.trusty.gatekeeper"
#define FOX_GK_VERIFY (1 << 1)
#define FOX_GK_RESP_BIT 1
#define FOX_GK_ERROR_NONE 0
#define FOX_GK_ERROR_RETRY 2

static void Fox_Put32(std::vector<uint8_t>& b, uint32_t v) {
	const uint8_t* p = reinterpret_cast<const uint8_t*>(&v);
	b.insert(b.end(), p, p + sizeof(v));
}

static void Fox_PutBuf(std::vector<uint8_t>& b, const uint8_t* d, size_t n) {
	Fox_Put32(b, (uint32_t)n);
	b.insert(b.end(), d, d + n);
}

// GateKeeper::Verify through the Trusty TA. Request/response layout is
// libgatekeeper's (gatekeeper_messages.cpp, host endianness):
//   req  = cmd u32 | error u32 | user_id u32 | challenge u64 | len+handle | len+password
//   resp = cmd u32 | error u32 | user_id u32 | len+auth_token | reenroll u8
static bool Fox_Trusty_Gatekeeper_Verify(uint32_t uid, const std::string& handle,
		const std::vector<uint8_t>& password, std::vector<uint8_t>* auth_token) {
	int fd = open("/dev/trusty-ipc-dev0", O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		printf("[unified] cannot open trusty ipc: %s\n", strerror(errno));
		return false;
	}
	if (ioctl(fd, FOX_TIPC_IOC_CONNECT, FOX_GK_PORT) < 0) {
		printf("[unified] cannot connect to %s: %s\n", FOX_GK_PORT, strerror(errno));
		close(fd);
		return false;
	}
	std::vector<uint8_t> req;
	Fox_Put32(req, FOX_GK_VERIFY);
	Fox_Put32(req, FOX_GK_ERROR_NONE);
	Fox_Put32(req, uid);
	uint64_t challenge = 0;
	const uint8_t* c = reinterpret_cast<const uint8_t*>(&challenge);
	req.insert(req.end(), c, c + sizeof(challenge));
	Fox_PutBuf(req, reinterpret_cast<const uint8_t*>(handle.data()), handle.size());
	Fox_PutBuf(req, password.data(), password.size());

	bool ok = false;
	uint8_t resp[1024];
	ssize_t w = write(fd, req.data(), req.size());
	ssize_t r = (w == (ssize_t)req.size()) ? read(fd, resp, sizeof(resp)) : -1;
	OPENSSL_cleanse(req.data(), req.size());
	close(fd);
	if (r < 12) {
		printf("[unified] gatekeeper TA: bad reply (w=%zd r=%zd)\n", w, r);
		return false;
	}
	uint32_t cmd, error;
	memcpy(&cmd, resp, 4);
	memcpy(&error, resp + 4, 4);
	if (cmd != (FOX_GK_VERIFY | FOX_GK_RESP_BIT)) {
		printf("[unified] gatekeeper TA: unexpected reply cmd %u\n", cmd);
	} else if (error == FOX_GK_ERROR_RETRY) {
		uint32_t timeout = 0;
		if (r >= 16) memcpy(&timeout, resp + 12, 4);
		printf("[unified] gatekeeper TA: throttled, retry in %u ms\n", timeout);
	} else if (error != FOX_GK_ERROR_NONE) {
		printf("[unified] gatekeeper TA: verify failed (error %u)\n", error);
	} else if (r >= 16) {
		uint32_t len;
		memcpy(&len, resp + 12, 4);
		if (len == sizeof(hw_auth_token_t) && (size_t)r >= 16 + (size_t)len) {
			auth_token->assign(resp + 16, resp + 16 + len);
			ok = true;
		} else {
			printf("[unified] gatekeeper TA: auth token size %u\n", len);
		}
	}
	OPENSSL_cleanse(resp, sizeof(resp));
	return ok;
}

// Same conversion as the secdis path in Decrypt_User_Synth_Pass.
static bool Fox_Add_Auth_Token(const std::vector<uint8_t>& token) {
	if (token.size() != sizeof(hw_auth_token_t))
		return false;
	const hw_auth_token_t* hwAuthToken = reinterpret_cast<const hw_auth_token_t*>(token.data());
	HardwareAuthToken authToken;
	authToken.timestamp.milliSeconds = betoh64(hwAuthToken->timestamp);
	authToken.challenge = hwAuthToken->challenge;
	authToken.userId = hwAuthToken->user_id;
	authToken.authenticatorId = hwAuthToken->authenticator_id;
	authToken.authenticatorType = static_cast<HardwareAuthenticatorType>(
			betoh32(hwAuthToken->authenticator_type));
	authToken.mac.assign(&hwAuthToken->hmac[0], &hwAuthToken->hmac[32]);
	::ndk::SpAIBinder binder(AServiceManager_checkService("android.security.authorization"));
	auto service = aidl::android::security::authorization::IKeystoreAuthorization::fromBinder(binder);
	if (service == nullptr) {
		printf("[unified] keystore authorization service not available\n");
		return false;
	}
	auto rc = service->addAuthToken(authToken);
	if (!rc.isOk()) {
		printf("[unified] addAuthToken failed: %s\n", rc.getDescription().c_str());
		return false;
	}
	return true;
}

// AES/GCM/NoPadding decrypt with a locksettings Keystore key (128-bit tag
// appended to the ciphertext, as javax.crypto produces it).
static bool Fox_Keystore_Gcm_Decrypt(const std::string& alias, const std::vector<uint8_t>& iv,
		const std::vector<uint8_t>& ct, std::vector<uint8_t>* out) {
	::ndk::SpAIBinder ksBinder(AServiceManager_checkService("android.system.keystore2.IKeystoreService/default"));
	auto ks = ks2::IKeystoreService::fromBinder(ksBinder);
	if (ks == nullptr) {
		printf("[unified] keystore2 not available\n");
		return false;
	}
	ks2::KeyEntryResponse entry;
	auto rc = ks->getKeyEntry(keystore::keyDescriptor(alias), &entry);
	if (!rc.isOk()) {
		printf("[unified] key '%s' not found: %s\n", alias.c_str(), rc.getDescription().c_str());
		return false;
	}
	auto params = keymint::AuthorizationSetBuilder()
		.Authorization(keymint::TAG_ALGORITHM, keymint::Algorithm::AES)
		.Authorization(keymint::TAG_BLOCK_MODE, keymint::BlockMode::GCM)
		.Padding(keymint::PaddingMode::NONE)
		.Authorization(keymint::TAG_PURPOSE, keymint::KeyPurpose::DECRYPT)
		.Authorization(keymint::TAG_NONCE, iv)
		.Authorization(keymint::TAG_MAC_LENGTH, 128);
	ks2::CreateOperationResponse op;
	rc = entry.iSecurityLevel->createOperation(entry.metadata.key, params.vector_data(), true, &op);
	if (!rc.isOk()) {
		// KEY_USER_NOT_AUTHENTICATED here means the auth token was not accepted.
		printf("[unified] createOperation failed: %s\n", rc.getDescription().c_str());
		return false;
	}
	std::optional<std::vector<uint8_t>> plain;
	rc = op.iOperation->finish(ct, {}, &plain);
	if (!rc.isOk() || !plain) {
		printf("[unified] decrypt failed: %s\n", rc.getDescription().c_str());
		return false;
	}
	*out = std::move(*plain);
	return true;
}

static std::vector<uint8_t> Fox_Unhex(const std::string& h) {
	std::vector<uint8_t> out;
	for (size_t i = 0; i + 1 < h.size(); i += 2)
		out.push_back((uint8_t)strtoul(h.substr(i, 2).c_str(), nullptr, 16));
	return out;
}

// SyntheticPassword.deriveGkPassword() = deriveSubkey("sp-gk-authentication"):
// V3 -> SP800-108 (HMAC-SHA256) with the personalization context,
// V1/V2 -> personalizedHash (SHA-512 over the padded label + SP).
// V4 -> SP800-108 with HMAC-SHA512 (first 32 bytes), as for the V4 FBE key.
static bool Fox_Derive_Gk_Password(const fox_sp_entry& e, std::vector<uint8_t>* out) {
	static const char* kLabel = "sp-gk-authentication";
	const char* sp = reinterpret_cast<const char*>(e.sp.data());
	if (e.version == 3) {
		*out = Fox_Unhex(PersonalizedHashSP800(kLabel, PERSONALISATION_CONTEXT, sp, e.sp.size()));
		return out->size() == 32;
	}
	if (e.version == 4) {
		// same KDF as the V4 FBE key (vold ed212cd): SP800-108, HMAC-SHA512
		*out = Fox_Unhex(PersonalizedHashSP800Sha512(kLabel, PERSONALISATION_CONTEXT, sp, e.sp.size()));
		return out->size() == 32;
	}
	void* h = PersonalizedHashBinary(kLabel, sp, e.sp.size());
	if (!h)
		return false;
	out->assign((uint8_t*)h, (uint8_t*)h + SHA512_DIGEST_LENGTH);
	OPENSSL_cleanse(h, SHA512_DIGEST_LENGTH);
	free(h);
	return true;
}

// Where the encrypted random password of a unified-lock profile lives:
// - up to Android 16: /data/system/users/<id>/gatekeeper.profile.key
//   (LockSettingsStorage.getChildProfileLockFile);
// - Android 17 (seen on stallion CP4A.261205.008.B4, not yet in public
//   AOSP): /data/system_de/<id>/spblob/<protector>.profile_pwd, 108 bytes,
//   the same size as the old IV(12) + AES-GCM(80-char password) + tag(16).
// Returns the first file found, or "".
static std::string Fox_Profile_Lock_File(userid_t user_id) {
	struct stat st;
	std::string legacy = "/data/system/users/" + std::to_string(user_id) + "/gatekeeper.profile.key";
	if (stat(legacy.c_str(), &st) == 0 && st.st_size > 12)
		return legacy;
	std::string dir = "/data/system_de/" + std::to_string(user_id) + "/spblob/";
	std::string found;
	if (DIR* d = opendir(dir.c_str())) {
		while (struct dirent* e = readdir(d)) {
			std::string n = e->d_name;
			const std::string suffix = ".profile_pwd";
			if (n.size() > suffix.size()
					&& n.compare(n.size() - suffix.size(), suffix.size(), suffix) == 0
					&& stat((dir + n).c_str(), &st) == 0 && st.st_size > 12) {
				found = dir + n;
				break;
			}
		}
		closedir(d);
	}
	return found;
}

extern "C" bool Is_Unified_Profile(const userid_t user_id) {
	return user_id != 0 && !Fox_Profile_Lock_File(user_id).empty();
}

// Aliases in the locksettings Keystore namespace that may hold the profile
// key, in order:
// 1. profile_key_name_decrypt_<id>.<protector> - Android 17 (stallion
//    CP4A.261205.008.B4 lists exactly this next to <protector>.profile_pwd);
// 2. profile_key_name_decrypt_<id> - Android <= 16;
// 3. any other profile_key_name_decrypt_<id>.* alias.
// The unified_profile_cache_* keys are not candidates (in-memory password
// cache; decrypting the lock with it gives VERIFICATION_FAILED). All
// aliases with "profile" are logged.
static std::vector<std::string> Fox_Profile_Key_Aliases(userid_t user_id, const std::string& protector) {
	std::vector<std::string> out;
	const std::string base = "profile_key_name_decrypt_" + std::to_string(user_id);
	if (!protector.empty())
		out.push_back(base + "." + protector);
	out.push_back(base);
	::ndk::SpAIBinder ksBinder(AServiceManager_checkService("android.system.keystore2.IKeystoreService/default"));
	auto ks = ks2::IKeystoreService::fromBinder(ksBinder);
	if (ks == nullptr)
		return out;
	std::vector<ks2::KeyDescriptor> entries;
	auto rc = ks->listEntries(ks2::Domain::SELINUX, NAMESPACE_LOCKSETTINGS, &entries);
	if (!rc.isOk()) {
		printf("[unified] listEntries failed: %s\n", rc.getDescription().c_str());
		return out;
	}
	printf("[unified] locksettings keystore: %zu entries\n", entries.size());
	std::vector<std::string> present;
	for (auto& e : entries) {
		if (!e.alias || e.alias->find("profile") == std::string::npos)
			continue;
		printf("[unified]   alias %s\n", e.alias->c_str());
		present.push_back(*e.alias);
		if (e.alias->compare(0, base.size() + 1, base + ".") == 0
				&& std::find(out.begin(), out.end(), *e.alias) == out.end())
			out.push_back(*e.alias);
	}
	// Known-absent names are dropped so the log shows only real attempts.
	if (!present.empty()) {
		std::vector<std::string> kept;
		for (auto& a : out)
			if (std::find(present.begin(), present.end(), a) != present.end())
				kept.push_back(a);
		if (!kept.empty())
			out.swap(kept);
	}
	return out;
}

extern "C" bool Decrypt_User_Unified_Profile(const userid_t user_id, const userid_t parent_id) {
	printf("[unified] user %u: trying the lock tied to user %u\n", user_id, parent_id);
	const std::string lock_file = Fox_Profile_Lock_File(user_id);
	if (lock_file.empty()) {
		printf("[unified] no gatekeeper.profile.key / *.profile_pwd, the profile has a lock of its own\n");
		return false;
	}
	std::string blob;
	if (!android::base::ReadFileToString(lock_file, &blob) || blob.size() <= 12 + 16) {
		printf("[unified] cannot read %s\n", lock_file.c_str());
		return false;
	}
	printf("[unified] profile lock: %s (%zu bytes, first bytes %02x %02x)\n", lock_file.c_str(),
			blob.size(), (unsigned char)blob[0], (unsigned char)blob[1]);
	auto it = fox_sp_cache.find(parent_id);
	if (it == fox_sp_cache.end() || it->second.sp.empty()) {
		printf("[unified] user %u was not unlocked in this session\n", parent_id);
		return false;
	}
	// 1. Gatekeeper-verify the parent's SP handle -> auth token for its SID.
	std::string sp_handle;
	char path[PATH_MAX];
	snprintf(path, sizeof(path), "/data/system_de/%u/spblob/%016x.handle", parent_id, 0);
	if (!android::base::ReadFileToString(path, &sp_handle) || sp_handle.empty()) {
		printf("[unified] cannot read %s\n", path);
		return false;
	}
	std::vector<uint8_t> gk_password, token;
	if (!Fox_Derive_Gk_Password(it->second, &gk_password))
		return false;
	bool verified = Fox_Trusty_Gatekeeper_Verify(parent_id, sp_handle, gk_password, &token);
	Fox_Wipe(gk_password);
	if (!verified || !Fox_Add_Auth_Token(token))
		return false;
	printf("[unified] auth token for user %u added\n", parent_id);

	// 2. Decrypt the profile's random password with the auth-bound key.
	// Layout IV(12) + ciphertext + tag(16); a small header in front of it
	// (version/type bytes) is tried too: the 80-char password fits best.
	std::vector<size_t> offsets;
	for (size_t off = 0; off <= 4 && blob.size() > off + 12 + 16; off++)
		if (blob.size() - off - 12 - 16 == 80) offsets.insert(offsets.begin(), off);
		else offsets.push_back(off);
	std::vector<uint8_t> tied;
	bool got = false;
	// <protector>.profile_pwd -> <protector> (Android 17 key alias suffix)
	std::string protector;
	{
		size_t slash = lock_file.rfind('/'), dot = lock_file.rfind(".profile_pwd");
		if (dot != std::string::npos && slash != std::string::npos && dot > slash + 1)
			protector = lock_file.substr(slash + 1, dot - slash - 1);
	}
	for (const auto& alias : Fox_Profile_Key_Aliases(user_id, protector)) {
		for (size_t off : offsets) {
			std::vector<uint8_t> iv(blob.begin() + off, blob.begin() + off + 12);
			std::vector<uint8_t> ct(blob.begin() + off + 12, blob.end());
			if (Fox_Keystore_Gcm_Decrypt(alias, iv, ct, &tied)) {
				printf("[unified] profile password decrypted (alias %s, offset %zu, %zu bytes)\n",
						alias.c_str(), off, tied.size());
				got = true;
				break;
			}
		}
		if (got) break;
	}
	if (!got)
		return false;

	// 3. It is an ordinary password credential from here on.
	std::string tied_password(tied.begin(), tied.end());
	Fox_Wipe(tied);
	bool ok = Decrypt_User_Synth_Pass(user_id, tied_password);
	OPENSSL_cleanse(&tied_password[0], tied_password.size());
	printf("[unified] user %u %s\n", user_id, ok ? "decrypted" : "NOT decrypted");
	return ok;
}

extern "C" int Get_Password_Type(const userid_t user_id, std::string& filename) {
	struct stat st;
	char spblob_path_char[PATH_MAX];
	sprintf(spblob_path_char, "/data/system_de/%d/spblob/", user_id);
	if (stat(spblob_path_char, &st) == 0) {
		std::string spblob_path = spblob_path_char;
		KeystoreInfo keystore_info;
		std::string handle_str = keystore_info.getHandle(user_id);
		printf("Handle is '%s'\n", handle_str.c_str());
		password_data_struct pwd;
		if (!Get_Password_Data(spblob_path, handle_str, &pwd)) {
			printf("Failed to Get_Password_Data\n");
			return 0;
		}
		// In Android type 1 is pattern
		// In Android <11 type 2 is PIN or password
		// In Android 11+ type 3 is PIN and type 4 is password
		if (pwd.password_type == 2) {
			printf("password type: password/PIN\n");
			return 1; // In TWRP this means password or PIN (Android <11)
		} else if (pwd.password_type == 4) {
			printf("password type: password\n");
			return 1; // In TWRP this means password
		} else if (pwd.password_type == 1) {
			printf("password type: pattern\n");
			return 2; // In TWRP this means pattern
		} else if (pwd.password_type == 3) {
			printf("password type: PIN\n");
			return 3; // In TWRP this means PIN
		}
		printf("using default password\n");
		return 0; // We'll try the default password
	}
	std::string path;
    if (user_id == 0) {
		path = "/data/system/";
	} else {
		char user_id_str[5];
		sprintf(user_id_str, "%i", user_id);	
		path = "/data/system/users/";
		path += user_id_str;
		path += "/";
	}
	filename = path + "gatekeeper.password.key";
	if (stat(filename.c_str(), &st) == 0 && st.st_size > 0)
		return 1;
	filename = path + "gatekeeper.pattern.key";
	if (stat(filename.c_str(), &st) == 0 && st.st_size > 0)
		return 2;
	printf("Unable to locate gatekeeper password file '%s'\n", filename.c_str());
	filename = "";
	return 0;
}

extern "C" bool Decrypt_User(const userid_t user_id, const std::string& Password) {
	printf("Attempting to decrypt user\n");
    uint8_t *auth_token;
    uint32_t auth_token_len;
    int ret;

    struct stat st;
    if (user_id > 9999) {
		printf("user_id is too big\n");
		return false;
	}
    std::string filename;
    bool Default_Password = (Password == "!");
    if (Get_Password_Type(user_id, filename) == 0 && !Default_Password) {
		printf("Unknown password type\n");
		return false;
	}

	if (Default_Password) {
		if (!Decrypt_CE_storage(user_id, "!")) {
			return Decrypt_User_Synth_Pass(user_id, Password);
		}
		return true;
	}
	if (stat("/data/system_de/0/spblob", &st) == 0) {
		printf("Using synthetic password method\n");
		return Decrypt_User_Synth_Pass(user_id, Password);
	}
	// printf("password filename is '%s'\n", filename.c_str());
	if (stat(filename.c_str(), &st) != 0) {
		printf("error stat'ing key file: %s\n", strerror(errno));
		return false;
	}
	std::string handle;
    if (!android::base::ReadFileToString(filename, &handle)) {
		printf("Failed to read '%s'\n", filename.c_str());
		return false;
	}
    bool should_reenroll;
	bool request_reenroll = false;
	android::sp<android::hardware::gatekeeper::V1_0::IGatekeeper> gk_device;
	gk_device = ::android::hardware::gatekeeper::V1_0::IGatekeeper::getService();
	if (gk_device == nullptr)
		return false;
	android::hardware::hidl_vec<uint8_t> curPwdHandle;
	curPwdHandle.setToExternal(const_cast<uint8_t *>((const uint8_t *)handle.c_str()), st.st_size);
	android::hardware::hidl_vec<uint8_t> enteredPwd;
	enteredPwd.setToExternal(const_cast<uint8_t *>((const uint8_t *)Password.c_str()), Password.size());



	android::hardware::Return<void> hwRet =
		gk_device->verify(user_id, 0 /* challange */,
						  curPwdHandle,
						  enteredPwd,
						  [&ret, &request_reenroll, &auth_token, &auth_token_len]
							(const android::hardware::gatekeeper::V1_0::GatekeeperResponse &rsp) {
								ret = static_cast<int>(rsp.code); // propagate errors
								if (rsp.code >= android::hardware::gatekeeper::V1_0::GatekeeperStatusCode::STATUS_OK) {
									printf("GateKeeper status ok\n");
									auth_token = new uint8_t[rsp.data.size()];
									auth_token_len = rsp.data.size();
									memcpy(auth_token, rsp.data.data(), auth_token_len);
									request_reenroll = (rsp.code == android::hardware::gatekeeper::V1_0::GatekeeperStatusCode::STATUS_REENROLL);
									ret = 0; // all success states are reported as 0
								} else if (rsp.code == android::hardware::gatekeeper::V1_0::GatekeeperStatusCode::ERROR_RETRY_TIMEOUT && rsp.timeout > 0) {
									printf("GateKeeper response timeout\n");
									ret = rsp.timeout;
								} else {
									printf("GateKeeper response error\n");
								}
							}
						 );
	if (!hwRet.isOk()) {
		return false;
	}

	char token_hex[(auth_token_len*2)+1];
	token_hex[(auth_token_len*2)] = 0;
	uint32_t i;
	for (i=0;i<auth_token_len;i++) {
		sprintf(&token_hex[2*i], "%02X", auth_token[i]);
	}
	// The secret is "Android FBE credential hash" plus appended 0x00 to reach 128 bytes then append the user's password then feed that to sha512sum
	std::string secret = HashPassword(Password);
	if (!Decrypt_CE_storage(user_id, secret)) {
		return false;
	}
	return true;
}
}
