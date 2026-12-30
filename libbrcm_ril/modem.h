/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Questions to the modem, and their answers.
 */
#ifndef HAWAII_RIL_MODEM_H
#define HAWAII_RIL_MODEM_H

#include <log/log.h>
#include <stdbool.h>
#include <stdint.h>

#include "../libcapi2/capi2.h"

enum { SIM_COUNT_MAX = 2 };

/* The functions of libcapi2 */
#define REQUEST(name, ...) void CAPI2_##name(struct capi2_client *client, ##__VA_ARGS__)
REQUEST(CcApi_AcceptVoiceCall, uint8_t call);
REQUEST(CcApi_AcceptWaitingCall);
REQUEST(CcApi_EndCall, uint8_t call);
REQUEST(CcApi_EndMPTYCalls);
REQUEST(CcApi_GetAllCallIndex);
REQUEST(CcApi_GetAllCallStates);
REQUEST(CcApi_GetCallNumber, uint8_t call);
REQUEST(CcApi_GetCallType, uint8_t call);
REQUEST(CcApi_GetElement, int32_t element, const CcApi_CompareObject *compare);
REQUEST(CcApi_HoldCall, uint8_t call);
REQUEST(CcApi_IsCurrentStateMpty, uint8_t call);
REQUEST(CcApi_JoinCall, uint8_t call);
REQUEST(CcApi_MakeVoiceCall, const uint8_t *number, VoiceCallParam param);
REQUEST(CcApi_ResetDtmfToneTimer, uint8_t call, int32_t timer);
REQUEST(CcApi_RetrieveCall, uint8_t call);
REQUEST(CcApi_SendDtmfTone, const ApiDtmf *tone);
REQUEST(CcApi_SetDtmfToneTimer, uint8_t call, int32_t timer, uint32_t duration);
REQUEST(CcApi_SetElement, int32_t element, const CcApi_CompareObject *compare,
        const CcApi_ElementValue *value);
REQUEST(CcApi_SplitCall, uint8_t call);
REQUEST(CcApi_StopDtmfTone, const ApiDtmf *tone);
REQUEST(CcApi_SwapCall, uint8_t call);
REQUEST(CcApi_TransferCall, uint8_t call);
REQUEST(ISimApi_ActivateIsimAppli);
REQUEST(ISimApi_IsIsimSupported);
REQUEST(MsDbApi_GetElement, int32_t element);
REQUEST(MsDbApi_SYS_EnableCellInfoMsg, uint8_t on);
REQUEST(MsDbApi_SetElement, const MS_Element *element);
REQUEST(NetRegApi_AbortPlmnSelect);
REQUEST(NetRegApi_GetPLMNNameByCode, uint16_t mcc, uint8_t mnc, uint16_t lac, uint8_t ucs2);
REQUEST(NetRegApi_PlmnSelect, uint8_t ucs2, int32_t mode, int32_t format, const char *plmn);
REQUEST(NetRegApi_SearchAvailablePLMN);
REQUEST(NetRegApi_SetMSClass, uint8_t ms_class);
REQUEST(NetRegApi_SetSupportedRATandBand, int32_t rat1, int32_t band1, int32_t rat2,
        int32_t band2);
REQUEST(NetRegApi_SetTZUpdateMode, int32_t mode);
REQUEST(PbkApi_SendWriteEntryReq, int32_t list, uint8_t is_fax, uint16_t index,
        uint8_t number_type, const char *number, int32_t name_coding, uint8_t name_size,
        const uint8_t *name);
REQUEST(PchExApi_BuildIpConfigOptions, const char *user, const char *password, int32_t login);
REQUEST(PchExApi_GetDecodedProtConfig, uint8_t number);
REQUEST(PchExApi_SendPDPActivateReq, uint8_t number, int32_t reason, const PCHProtConfig *options);
REQUEST(PchExApi_SendPDPDeactivateReq, uint8_t number);
REQUEST(PdpApi_RejectNWIPDPActivation, const PCHPDPAddress *address, int32_t cause,
        const PCHAPN *apn);
REQUEST(PdpApi_SetPDPContext, uint8_t number, uint8_t parameters, const uint8_t *type,
        const uint8_t *apn, const uint8_t *address, uint8_t data_compression,
        uint8_t header_compression);
REQUEST(PdpApi_SetPDPNWIControlFlag, uint8_t flag);
REQUEST(PhoneCtrlApi_GetRxSignalInfo);
REQUEST(SatkApi_SendEnvelopeCmdReq, const uint8_t *data, uint8_t size);
REQUEST(SatkApi_SendTerminalRspReq, const uint8_t *data, uint8_t size);
REQUEST(PhoneCtrlApi_GetSystemState);
REQUEST(PhoneCtrlApi_ProcessNoRfReq);
REQUEST(PhoneCtrlApi_ProcessPowerUpReq);
REQUEST(PhoneCtrlApi_SetPagingStatus, uint8_t status);
REQUEST(PhoneCtrlApi_SetRssiThreshold, uint8_t gsm_level, uint8_t gsm_quality, uint8_t umts_level,
        uint8_t umts_quality);
REQUEST(SYSPARM_GetImeiString, int32_t sim);
REQUEST(SimApi_GetIMSI);
REQUEST(SimApi_GetPinStatus);
REQUEST(SimApi_IsOperationRestricted);
REQUEST(SimApi_IsPINBlocked, int32_t chv);
REQUEST(SimApi_IsPINRequired);
REQUEST(SimApi_IsPUKBlocked, int32_t chv);
REQUEST(SimApi_PowerOnOffCard, int32_t on, int32_t mode);
REQUEST(SimApi_SendChangeChvReq, int32_t chv, const CHVString *old_pin, const CHVString *new_pin);
REQUEST(SimApi_SendRemainingPinAttemptReq);
REQUEST(SimApi_SendSetChv1OnOffReq, const CHVString *pin, uint8_t on);
REQUEST(SimApi_SendSetOperStateReq, int32_t state, const CHVString *pin2);
REQUEST(SimApi_SendUnblockChvReq, int32_t chv, const PUKString *puk, const CHVString *new_pin);
REQUEST(SimApi_SendVerifyChvReq, int32_t chv, const CHVString *pin);
REQUEST(SimApi_SubmitRestrictedAccessReq, uint8_t socket_id, int32_t command, int32_t file,
        int32_t directory, uint8_t p1, uint8_t p2, uint8_t p3, uint8_t path_length,
        const uint16_t *path, const uint8_t *data);
REQUEST(SmsApi_AddCellBroadcastChnlReq, const uint8_t *channels, uint8_t size);
REQUEST(SmsApi_DeleteSmsMsgByIndexReq, int32_t storage, uint16_t record);
REQUEST(SmsApi_GetCBMI);
REQUEST(SmsApi_GetSMSStorageStatus, int32_t storage);
REQUEST(SmsApi_GetSMSrvCenterNumber, uint8_t record);
REQUEST(SmsApi_ReadSmsMsgReq, int32_t storage, uint16_t record);
REQUEST(SmsApi_RemoveCellBroadcastChnlReq, const char *channel);
REQUEST(SmsApi_SendAckToNetwork, int32_t type, int32_t ack);
REQUEST(SmsApi_SendMemAvailInd);
REQUEST(SmsApi_SendSMSPduReq, uint8_t length, const uint8_t *pdu, const Sms_411Addr *center);
REQUEST(SmsApi_SendSMSSrvCenterNumberUpdateReq, const SmsAddress *address, uint8_t record);
REQUEST(SmsApi_SetSmsReadStatusChangeMode, uint8_t mode);
REQUEST(SmsApi_SetVMIndOnOff, uint8_t on);
REQUEST(SmsApi_StartCellBroadcastForCMASReq, const MS_MN_CB_MSG_IDS *ids,
        const MS_MN_CB_LANGUAGES *languages);
REQUEST(SmsApi_StartMultiSmsTransferReq);
REQUEST(SmsApi_StartReceivingCellBroadcastReq);
REQUEST(SmsApi_StopMultiSmsTransferReq);
REQUEST(SmsApi_StopReceivingCellBroadcastReq);
REQUEST(SmsApi_WriteSMSPduToSIMSlotReq, uint8_t length, const uint8_t *pdu, int32_t status,
        uint16_t slot);
REQUEST(SsApi_DataReq, const SsApi_DataReq *request);
REQUEST(SsApi_SsReleaseReq, const SsApi_SrvReq *request);
REQUEST(SsApi_SsSrvReq, const SsApi_SrvReq *request);
REQUEST(SsApi_UssdSrvReq, const SsApi_UssdSrvReq *request);
#undef REQUEST
void CAPI2_SYSPARM_GetSWVersion(uint32_t transaction, uint8_t client_id);
void CAPI2_SYS_SetFilteredEventMask(uint32_t transaction, uint8_t client_id,
                                    const uint16_t *messages, uint8_t count, int32_t enable);

/*
 * A question: modem_begin(), a CAPI2 function with &q.client, modem_wait(),
 * modem_end(). MODEM_ASK does the first three.
 */
enum { MODEM_ANY = 0 };

struct modem_question {
    struct capi2_client client;
    int answer; /* the message to wait for, or MODEM_ANY; then the one that came */
    int timeout; /* seconds */
    bool notification; /* the answer comes with any transaction number */
    bool any_sim;      /* and that one for any SIM */
    bool done;
    struct rpc_received *received;
    int result;       /* of the answer; modem_wait() knows the good ones */
    const void *data; /* its content, until modem_end(), or NULL */
    struct modem_question *next;
};

bool modem_init(void);
/* sim: 0 or 1 */
void modem_begin(struct modem_question *question, int sim, int answer);
/* false: no answer, or an error */
bool modem_wait(struct modem_question *question);
void modem_end(struct modem_question *question);
void modem_forget(struct modem_question *question); /* no answer is wanted */

#define MODEM_ASK(question, sim, answer, function, ...) \
    (modem_begin(question, sim, answer), \
     CAPI2_##function(&(question)->client, ##__VA_ARGS__), modem_wait(question))

/* When only the answer itself matters */
#define TELL(sim, answer, function, ...) ({ \
    struct modem_question q_; \
    bool ok_ = MODEM_ASK(&q_, sim, answer, function, ##__VA_ARGS__); \
    modem_end(&q_); \
    if (!ok_) \
        ALOGE("sim %d: %s failed", sim, #function); \
    ok_; \
})

/* For a function whose answer comes as a notification */
#define TELL_AND_WAIT(sim, answer, function, ...) ({ \
    struct modem_question q_; \
    bool ok_ = MODEM_ASK_NOTIFICATION(&q_, sim, answer, function, ##__VA_ARGS__); \
    modem_end(&q_); \
    if (!ok_) \
        ALOGE("sim %d: %s failed", sim, #function); \
    ok_; \
})

/* Does not wait: everything that follows comes as a notification */
#define MODEM_START(sim, function, ...) ({ \
    struct modem_question q_; \
    modem_begin(&q_, sim, MODEM_ANY); \
    modem_forget(&q_); \
    CAPI2_##function(&q_.client, ##__VA_ARGS__); \
})

/* The same for functions whose real answer comes later, as a notification */
#define MODEM_ASK_NOTIFICATION(question, sim, answer, function, ...) \
    (modem_begin(question, sim, answer), (question)->notification = true, \
     (question)->timeout = 180, /* it may finish a search for networks first */ \
     CAPI2_##function(&(question)->client, ##__VA_ARGS__), modem_wait(question))

/* Reads a setting or state of the modem, size bytes */
bool modem_get_element(int sim, int element, void *value, size_t size);
bool modem_set_element(int sim, int element, const void *value, size_t size);
bool modem_set_flag(int sim, int element, uint8_t value);

/* Called in the order in which they come. The content is NULL when result says why. */
void on_modem_notification(int sim, int id, int result, const void *content);

#endif
