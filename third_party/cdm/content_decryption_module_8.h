// Copyright (c) 2012 The Chromium Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Version 8 of the CDM interface as in Chromium 53, reduced to what differs
// from content_decryption_module.h. The names that would clash with the newer
// interface carry the version number here (InputBuffer_8, Error_8).

#ifndef CDM_CONTENT_DECRYPTION_MODULE_8_H_
#define CDM_CONTENT_DECRYPTION_MODULE_8_H_

#include <stddef.h>

#include "content_decryption_module.h"

namespace cdm {

enum Error_8 : uint32_t {
  kNotSupportedError_8 = 9,
  kInvalidStateError_8 = 11,
  kInvalidAccessError_8 = 15,
  kQuotaExceededError_8 = 22,
  kUnknownError_8 = 30,
  kClientError_8 = 100,
  kOutputError_8 = 101
};

// The layout of the library in webOS 4.4. It differs from the header that LG
// published for its Chromium 53: three fields more, which the library does not
// read. The scheme is always "cenc" (AES-CTR).
struct InputBuffer_8 {
  const uint8_t* data;  // Pointer to the beginning of the input data.
  uint32_t data_size;   // Size (in bytes) of |data|.
  uint32_t reserved1;

  const uint8_t* key_id;  // Key ID to identify the decryption key.
  uint32_t key_id_size;   // Size (in bytes) of |key_id|.

  const uint8_t* iv;  // Initialization vector.
  uint32_t iv_size;   // Size (in bytes) of |iv|.

  const struct SubsampleEntry* subsamples;
  uint32_t num_subsamples;  // Number of subsamples in |subsamples|.

  int64_t timestamp;  // Presentation timestamp in microseconds.
  uint32_t reserved2;
  uint32_t reserved3;

  // Added by webOS. With 1 the sample stays encrypted and gets the metadata for
  // the secure path. With 0, for sound, it comes back ready to play.
  uint32_t is_video;
};
static_assert(sizeof(void*) != 4 || (offsetof(InputBuffer_8, key_id) == 12 &&
                                     offsetof(InputBuffer_8, timestamp) == 40 &&
                                     offsetof(InputBuffer_8, is_video) == 56),
              "layout of webOS 4.4");

class CDM_CLASS_API Host_8;

class CDM_CLASS_API ContentDecryptionModule_8 {
 public:
  static const int kVersion = 8;
  typedef Host_8 Host;

  virtual void Initialize(bool allow_distinctive_identifier,
                          bool allow_persistent_state) = 0;
  virtual void SetServerCertificate(uint32_t promise_id,
                                    const uint8_t* server_certificate_data,
                                    uint32_t server_certificate_data_size) = 0;
  virtual void CreateSessionAndGenerateRequest(uint32_t promise_id,
                                               SessionType session_type,
                                               InitDataType init_data_type,
                                               const uint8_t* init_data,
                                               uint32_t init_data_size) = 0;
  virtual void LoadSession(uint32_t promise_id,
                           SessionType session_type,
                           const char* session_id,
                           uint32_t session_id_size) = 0;
  virtual void UpdateSession(uint32_t promise_id,
                             const char* session_id,
                             uint32_t session_id_size,
                             const uint8_t* response,
                             uint32_t response_size) = 0;
  virtual void CloseSession(uint32_t promise_id,
                            const char* session_id,
                            uint32_t session_id_size) = 0;
  virtual void RemoveSession(uint32_t promise_id,
                             const char* session_id,
                             uint32_t session_id_size) = 0;
  virtual void TimerExpired(void* context) = 0;
  virtual Status Decrypt(const InputBuffer_8& encrypted_buffer,
                         DecryptedBlock* decrypted_buffer) = 0;

  // An entry that the library of webOS 4 has in addition; its purpose is not
  // known. It only keeps the place in the table and must not be called.
  virtual void WebosReserved1() = 0;

  // The decoder calls (InitializeAudioDecoder, InitializeVideoDecoder,
  // DeinitializeDecoder, ResetDecoder, DecryptAndDecodeFrame,
  // DecryptAndDecodeSamples). They are not used here, so that they are only
  // declared as places in the table as well.
  virtual void Decoder1() = 0;
  virtual void Decoder2() = 0;
  virtual void Decoder3() = 0;
  virtual void Decoder4() = 0;
  virtual void Decoder5() = 0;
  virtual void Decoder6() = 0;

  virtual void OnPlatformChallengeResponse(
      const PlatformChallengeResponse& response) = 0;
  virtual void OnQueryOutputProtectionStatus(
      QueryResult result,
      uint32_t link_mask,
      uint32_t output_protection_mask) = 0;

  // Second additional entry of webOS 4, see WebosReserved1().
  virtual void WebosReserved2() = 0;

  virtual void Destroy() = 0;

 protected:
  ContentDecryptionModule_8() {}
  virtual ~ContentDecryptionModule_8() {}
};

class CDM_CLASS_API Host_8 {
 public:
  static const int kVersion = 8;

  virtual Buffer* Allocate(uint32_t capacity) = 0;
  virtual void SetTimer(int64_t delay_ms, void* context) = 0;
  virtual Time GetCurrentWallTime() = 0;
  virtual void OnResolveNewSessionPromise(uint32_t promise_id,
                                          const char* session_id,
                                          uint32_t session_id_size) = 0;
  virtual void OnResolvePromise(uint32_t promise_id) = 0;
  virtual void OnRejectPromise(uint32_t promise_id,
                               Error_8 error,
                               uint32_t system_code,
                               const char* error_message,
                               uint32_t error_message_size) = 0;
  virtual void OnSessionMessage(const char* session_id,
                                uint32_t session_id_size,
                                MessageType message_type,
                                const char* message,
                                uint32_t message_size,
                                const char* legacy_destination_url,
                                uint32_t legacy_destination_url_length) = 0;
  virtual void OnSessionKeysChange(const char* session_id,
                                   uint32_t session_id_size,
                                   bool has_additional_usable_key,
                                   const KeyInformation* keys_info,
                                   uint32_t keys_info_count) = 0;
  virtual void OnExpirationChange(const char* session_id,
                                  uint32_t session_id_size,
                                  Time new_expiry_time) = 0;
  virtual void OnSessionClosed(const char* session_id,
                               uint32_t session_id_size) = 0;
  virtual void OnLegacySessionError(const char* session_id,
                                    uint32_t session_id_length,
                                    Error_8 error,
                                    uint32_t system_code,
                                    const char* error_message,
                                    uint32_t error_message_length) = 0;
  virtual void SendPlatformChallenge(const char* service_id,
                                     uint32_t service_id_size,
                                     const char* challenge,
                                     uint32_t challenge_size) = 0;
  virtual void EnableOutputProtection(uint32_t desired_protection_mask) = 0;
  virtual void QueryOutputProtectionStatus() = 0;
  virtual void OnDeferredInitializationDone(StreamType stream_type,
                                            Status decoder_status) = 0;
  virtual FileIO* CreateFileIO(FileIOClient* client) = 0;

 protected:
  Host_8() {}
  virtual ~Host_8() {}
};

}  // namespace cdm

#endif  // CDM_CONTENT_DECRYPTION_MODULE_8_H_
