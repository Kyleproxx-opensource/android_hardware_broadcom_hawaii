/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * The functions of Broadcom's CAPI2 that libbrcm_ril uses: every one sends a
 * request to the modem. The answer goes to the callback of the client.
 */
#include <string.h>

#include "capi2.h"

#define EXPORT __attribute__((visibility("default")))

static void send(struct capi2_client *client, int id, int answer, const void *body, size_t size)
{
    static uint32_t last_dialog;
    struct capi2_message message;

    if (!client->dialog)
        client->dialog = __sync_add_and_fetch(&last_dialog, 1) | 0x80000000;

    memset(&message, 0, sizeof(message));
    message.id = id;
    message.client_id = client->id;
    message.client = *client;
    message.answer = answer;
    if (size)
        memcpy(message.body, body, size);

    struct rpc_message request = {
        .id = id,
        .transaction = client->transaction,
        .client_id = client->id,
        .data = &message,
    };
    RPC_SerializeReq(&request);
}

static void ignore_request(struct rpc_message *message, struct rpc_received *received,
                           uint32_t user_data)
{
    RPC_SYSFreeResultDataBuffer(received);
}

EXPORT uint8_t CAPI2_SYS_RegisterClient(uint32_t unused, rpc_message_callback response,
                                        void (*ack)(uint32_t, uint8_t, int, uint32_t),
                                        rpc_flow_callback flow, rpc_notification_callback notify)
{
    static bool registered;
    struct rpc_client client = {
        .request = ignore_request,
        .response = response,
        .ack = ack,
        .flow = flow,
        .types = capi2_types,
        /* the first client gets the notifications */
        .type_count = __sync_lock_test_and_set(&registered, true) ? 0 : capi2_type_count,
        .header_proc = (xdr_proc)capi2_pack_message,
        .header_size = sizeof(struct capi2_message),
        .notify = notify,
    };
    return RPC_SYS_GetClientID(RPC_SYS_RegisterClient(&client));
}

EXPORT void CAPI2_GetPayloadInfo(struct capi2_message *message, int id, void **content,
                                 uint32_t *size)
{
    *content = capi2_content(id, message->body);
    *size = RPC_GetMsgPayloadSize(id);
}

EXPORT void CAPI2_CcApi_AcceptDataCall(struct capi2_client *client, uint8_t callIndex)
{
    CcApi_AcceptDataCall_Req body = { .callIndex = callIndex };
    send(client, 0x43fa, CAPI2_ACK, &body, sizeof(body));
}

EXPORT void CAPI2_CcApi_AcceptVideoCall(struct capi2_client *client, uint8_t callIndex)
{
    CcApi_AcceptVideoCall_Req body = { .callIndex = callIndex };
    send(client, 0x43fe, CAPI2_ACK, &body, sizeof(body));
}

EXPORT void CAPI2_CcApi_AcceptVoiceCall(struct capi2_client *client, uint8_t callIndex)
{
    CcApi_AcceptVoiceCall_Req body = { .callIndex = callIndex };
    send(client, 0x43f8, CAPI2_ACK, &body, sizeof(body));
}

EXPORT void CAPI2_CcApi_AcceptWaitingCall(struct capi2_client *client)
{
    send(client, 0x43fc, CAPI2_ACK, NULL, 0);
}

EXPORT void CAPI2_CcApi_EndAllCalls(struct capi2_client *client)
{
    send(client, 0x43ee, CAPI2_ACK, NULL, 0);
}

EXPORT void CAPI2_CcApi_EndCall(struct capi2_client *client, uint8_t callIdx)
{
    CcApi_EndCall_Req body = { .callIdx = callIdx };
    send(client, 0x43ec, CAPI2_ACK, &body, sizeof(body));
}

EXPORT void CAPI2_CcApi_EndMPTYCalls(struct capi2_client *client)
{
    send(client, 0x43f4, CAPI2_ACK, NULL, 0);
}

EXPORT void CAPI2_CcApi_GetAllActiveCallIndex(struct capi2_client *client)
{
    send(client, 0x422c, 0x422d, NULL, 0);
}

EXPORT void CAPI2_CcApi_GetAllCallIndex(struct capi2_client *client)
{
    send(client, 0x4228, 0x4229, NULL, 0);
}

EXPORT void CAPI2_CcApi_GetAllCallStates(struct capi2_client *client)
{
    send(client, 0x4226, 0x4227, NULL, 0);
}

EXPORT void CAPI2_CcApi_GetAllHeldCallIndex(struct capi2_client *client)
{
    send(client, 0x422a, 0x422b, NULL, 0);
}

EXPORT void CAPI2_CcApi_GetAllMPTYCallIndex(struct capi2_client *client)
{
    send(client, 0x422e, 0x422f, NULL, 0);
}

EXPORT void CAPI2_CcApi_GetCNAPName(struct capi2_client *client, uint8_t callIndex)
{
    CcApi_GetCNAPName_Req body = { .callIndex = callIndex };
    send(client, 0x44b4, 0x44b5, &body, sizeof(body));
}

EXPORT void CAPI2_CcApi_GetCallIndexInThisState(struct capi2_client *client, int32_t cCallState)
{
    CcApi_GetCallIndexInThisState_Req body = { .cCallState = cCallState };
    send(client, 0x423e, 0x423f, &body, sizeof(body));
}

EXPORT void CAPI2_CcApi_GetCallNumber(struct capi2_client *client, uint8_t callIndex)
{
    CcApi_GetCallNumber_Req body = { .callIndex = callIndex };
    send(client, 0x4222, 0x4223, &body, sizeof(body));
}

EXPORT void CAPI2_CcApi_GetCallState(struct capi2_client *client, uint8_t callIndex)
{
    CcApi_GetCallState_Req body = { .callIndex = callIndex };
    send(client, 0x421c, 0x421d, &body, sizeof(body));
}

EXPORT void CAPI2_CcApi_GetCallType(struct capi2_client *client, uint8_t callIndex)
{
    CcApi_GetCallType_Req body = { .callIndex = callIndex };
    send(client, 0x421e, 0x421f, &body, sizeof(body));
}

EXPORT void CAPI2_CcApi_GetElement(struct capi2_client *client, int32_t element,
                                   const CcApi_CompareObject *compare)
{
    CcApi_GetElement_Req body = { .element = element, .compare = (CcApi_CompareObject *)compare };
    send(client, 0x46a6, 0x46a7, &body, sizeof(body));
}

EXPORT void CAPI2_CcApi_GetMPTYCallIndex(struct capi2_client *client)
{
    send(client, 0x421a, 0x421b, NULL, 0);
}

EXPORT void CAPI2_CcApi_GetNextActiveCallIndex(struct capi2_client *client)
{
    send(client, 0x4214, 0x4215, NULL, 0);
}

EXPORT void CAPI2_CcApi_GetNextWaitCallIndex(struct capi2_client *client)
{
    send(client, 0x4218, 0x4219, NULL, 0);
}

EXPORT void CAPI2_CcApi_HoldCall(struct capi2_client *client, uint8_t callIndex)
{
    CcApi_HoldCall_Req body = { .callIndex = callIndex };
    send(client, 0x4402, 0x303, &body, sizeof(body));
}

EXPORT void CAPI2_CcApi_IsCurrentStateMpty(struct capi2_client *client, uint8_t callIndex)
{
    CcApi_IsCurrentStateMpty_Req body = { .callIndex = callIndex };
    send(client, 0x44be, 0x44bf, &body, sizeof(body));
}

EXPORT void CAPI2_CcApi_JoinCall(struct capi2_client *client, uint8_t callIndex)
{
    CcApi_JoinCall_Req body = { .callIndex = callIndex };
    send(client, 0x440c, 0x303, &body, sizeof(body));
}

EXPORT void CAPI2_CcApi_MakeVideoCall(struct capi2_client *client, const uint8_t *number)
{
    CcApi_MakeVideoCall_Req body = { .number = (uint8_t *)number };
    send(client, 0x43ea, CAPI2_ACK, &body, sizeof(body));
}

EXPORT void CAPI2_CcApi_MakeVoiceCall(struct capi2_client *client, const uint8_t *number,
                                      VoiceCallParam param)
{
    CcApi_MakeVoiceCall_Req body = { .number = (uint8_t *)number, .voiceCallParam = param };
    send(client, 0x43e4, CAPI2_ACK, &body, sizeof(body));
}

EXPORT void CAPI2_CcApi_ResetDtmfToneTimer(struct capi2_client *client, uint8_t inCallIndex,
                                           int32_t dtmfTimer)
{
    CcApi_ResetDtmfToneTimer_Req body = { .inCallIndex = inCallIndex, .dtmfTimer = dtmfTimer };
    send(client, 0x4270, 0x4271, &body, sizeof(body));
}

EXPORT void CAPI2_CcApi_RetrieveCall(struct capi2_client *client, uint8_t callIndex)
{
    CcApi_RetrieveCall_Req body = { .callIndex = callIndex };
    send(client, 0x4406, 0x303, &body, sizeof(body));
}

EXPORT void CAPI2_CcApi_SendDtmfTone(struct capi2_client *client, const ApiDtmf *request)
{
    send(client, 0x4268, 0x4269, &request, sizeof(request));
}

EXPORT void CAPI2_CcApi_SetDtmfToneTimer(struct capi2_client *client, uint8_t inCallIndex,
                                         int32_t dtmfTimer, uint32_t duration)
{
    CcApi_SetDtmfToneTimer_Req body = {
        .inCallIndex = inCallIndex,
        .dtmfTimer = dtmfTimer,
        .duration = duration,
    };
    send(client, 0x426e, 0x426f, &body, sizeof(body));
}

EXPORT void CAPI2_CcApi_SetElement(struct capi2_client *client, int32_t element,
                                   const CcApi_CompareObject *compare,
                                   const CcApi_ElementValue *value)
{
    CcApi_SetElement_Req body = {
        .element = element,
        .compare = (CcApi_CompareObject *)compare,
        .value = (CcApi_ElementValue *)value,
    };
    send(client, 0x46a4, 0x46a5, &body, sizeof(body));
}

EXPORT void CAPI2_CcApi_SetVideoCallParam(struct capi2_client *client, VideoCallParam param)
{
    CcApi_SetVideoCallParam_Req body = { .videoCallParam = param };
    send(client, 0x4262, 0x4263, &body, sizeof(body));
}

EXPORT void CAPI2_CcApi_SplitCall(struct capi2_client *client, uint8_t callIndex)
{
    CcApi_SplitCall_Req body = { .callIndex = callIndex };
    send(client, 0x440a, 0x303, &body, sizeof(body));
}

EXPORT void CAPI2_CcApi_StopDtmfTone(struct capi2_client *client, const ApiDtmf *request)
{
    send(client, 0x426a, 0x426b, &request, sizeof(request));
}

EXPORT void CAPI2_CcApi_SwapCall(struct capi2_client *client, uint8_t callIndex)
{
    CcApi_SwapCall_Req body = { .callIndex = callIndex };
    send(client, 0x4408, 0x303, &body, sizeof(body));
}

EXPORT void CAPI2_CcApi_TransferCall(struct capi2_client *client, uint8_t callIndex)
{
    CcApi_TransferCall_Req body = { .callIndex = callIndex };
    send(client, 0x440e, 0x303, &body, sizeof(body));
}

EXPORT void CAPI2_DiagApi_MeasurmentReportReq(struct capi2_client *client, uint8_t inPeriodicReport,
                                              uint32_t interval)
{
    DiagApi_MeasurmentReportReq_Req body = {
        .inPeriodicReport = inPeriodicReport,
        .interval = interval,
    };
    send(client, 0x418c, 0x418d, &body, sizeof(body));
}

EXPORT void CAPI2_ISimApi_ActivateIsimAppli(struct capi2_client *client)
{
    send(client, 0x430a, 0xc65, NULL, 0);
}

EXPORT void CAPI2_ISimApi_IsIsimSupported(struct capi2_client *client)
{
    send(client, 0x4306, 0x4307, NULL, 0);
}

EXPORT void CAPI2_ISimApi_SendAuthenAkaReq(struct capi2_client *client, const uint8_t *rand,
                                           uint16_t rand_len, const uint8_t *autn,
                                           uint16_t autn_len)
{
    ISimApi_SendAuthenAkaReq_Req body = {
        .rand = (uint8_t *)rand,
        .rand_len = rand_len,
        .autn = (uint8_t *)autn,
        .autn_len = autn_len,
    };
    send(client, 0x4304, 0xc66, &body, sizeof(body));
}

EXPORT void CAPI2_LCS_L1_bb_isLocked(uint32_t transaction, uint8_t client_id, uint8_t watch)
{
    struct capi2_client client = { .id = client_id, .number = transaction, .transaction = transaction };
    LCS_L1_bb_isLocked_Req body = { .watch = watch };
    send(&client, 0x41ce, 0x41cf, &body, sizeof(body));
}

EXPORT void CAPI2_LcsApi_RrcMeasCtrlFailure(struct capi2_client *client, uint16_t inTransactionId,
                                            int32_t lcsRrcMcFailure, uint32_t errorCode)
{
    LcsApi_RrcMeasCtrlFailure_Req body = {
        .inTransactionId = inTransactionId,
        .lcsRrcMcFailure = lcsRrcMcFailure,
        .errorCode = errorCode,
    };
    send(client, 0x46b6, 0x46b7, &body, sizeof(body));
}

EXPORT void CAPI2_LcsApi_RrcRegisterDataHandler(struct capi2_client *client)
{
    send(client, 0x46b2, 0x46b3, NULL, 0);
}

EXPORT void CAPI2_LcsApi_RrcSendUlDcch(struct capi2_client *client, const uint8_t *data,
                                       uint32_t length)
{
    LcsApi_RrcSendUlDcch_Req body = { .data = (uint8_t *)data, .length = length };
    send(client, 0x46b4, 0x46b5, &body, sizeof(body));
}

EXPORT void CAPI2_LcsApi_RrcStatus(struct capi2_client *client, int32_t lcsRrcMcStatus)
{
    LcsApi_RrcStatus_Req body = { .lcsRrcMcStatus = lcsRrcMcStatus };
    send(client, 0x46b8, 0x46b9, &body, sizeof(body));
}

EXPORT void CAPI2_LcsApi_RrlpRegisterDataHandler(struct capi2_client *client)
{
    send(client, 0x46b0, 0x46b1, NULL, 0);
}

EXPORT void CAPI2_LcsApi_RrlpSendDataToNetwork(struct capi2_client *client, const uint8_t *data,
                                               uint32_t length)
{
    LcsApi_RrlpSendDataToNetwork_Req body = { .data = (uint8_t *)data, .length = length };
    send(client, 0x46ae, 0x46af, &body, sizeof(body));
}

EXPORT void CAPI2_LcsApi_SetGpsCapabilities(struct capi2_client *client, uint16_t inCapMask)
{
    LcsApi_SetGpsCapabilities_Req body = { .inCapMask = inCapMask };
    send(client, 0x46c0, 0x46c1, &body, sizeof(body));
}

EXPORT void CAPI2_MsDbApi_GetElement(struct capi2_client *client, int32_t ms_Element)
{
    MsDbApi_GetElement_Req body = { .ms_Element = ms_Element };
    send(client, 0x413a, 0x413b, &body, sizeof(body));
}

EXPORT void CAPI2_MsDbApi_SYS_EnableCellInfoMsg(struct capi2_client *client,
                                                uint8_t inEnableCellInfoMsg)
{
    MsDbApi_SYS_EnableCellInfoMsg_Req body = { .inEnableCellInfoMsg = inEnableCellInfoMsg };
    send(client, 0x41cc, 0x41cd, &body, sizeof(body));
}

EXPORT void CAPI2_MsDbApi_SetElement(struct capi2_client *client, const MS_Element *request)
{
    send(client, 0x4138, 0x4139, &request, sizeof(request));
}

EXPORT void CAPI2_MsDbApi_SetElementEx(struct capi2_client *client, uint8_t elemSize,
                                       const MS_Element *values)
{
    MsDbApi_SetElementEx_Req body = { .elemSize = elemSize, .values = (MS_Element *)values };
    send(client, 0x46fc, 0x46fd, &body, sizeof(body));
}

EXPORT void CAPI2_NetRegApi_AbortPlmnSelect(struct capi2_client *client)
{
    send(client, 0x4030, 0x4031, NULL, 0);
}

EXPORT void CAPI2_NetRegApi_CellLock(struct capi2_client *client, uint8_t Enable,
                                     int32_t bandSelect, uint8_t lockrat, uint16_t lockuarfcn,
                                     uint16_t lockpsc)
{
    NetRegApi_CellLock_Req body = {
        .Enable = Enable,
        .bandSelect = bandSelect,
        .lockrat = lockrat,
        .lockuarfcn = lockuarfcn,
        .lockpsc = lockpsc,
    };
    send(client, 0x4024, 0x4025, &body, sizeof(body));
}

EXPORT void CAPI2_NetRegApi_GetPLMNNameByCode(struct capi2_client *client, uint16_t mcc,
                                              uint8_t mnc, uint16_t lac, uint8_t ucs2)
{
    NetRegApi_GetPLMNNameByCode_Req body = { .mcc = mcc, .mnc = mnc, .lac = lac, .ucs2 = ucs2 };
    send(client, 0x4042, 0x4043, &body, sizeof(body));
}

EXPORT void CAPI2_NetRegApi_PlmnSelect(struct capi2_client *client, uint8_t ucs2,
                                       int32_t plmnSelectMode, int32_t plmnSelectFormat,
                                       const char *plmn)
{
    NetRegApi_PlmnSelect_Req body = {
        .ucs2 = ucs2,
        .plmnSelectMode = plmnSelectMode,
        .plmnSelectFormat = plmnSelectFormat,
        .plmn = (char *)plmn,
    };
    send(client, 0x402e, 0x402f, &body, sizeof(body));
}

EXPORT void CAPI2_NetRegApi_SearchAvailablePLMN(struct capi2_client *client)
{
    send(client, 0x403c, 0x202, NULL, 0);
}

EXPORT void CAPI2_NetRegApi_SelectBand(struct capi2_client *client, int32_t bandSelect)
{
    NetRegApi_SelectBand_Req body = { .bandSelect = bandSelect };
    send(client, 0x4020, 0x4021, &body, sizeof(body));
}

EXPORT void CAPI2_NetRegApi_SetMSClass(struct capi2_client *client, uint8_t msClass)
{
    NetRegApi_SetMSClass_Req body = { .msClass = msClass };
    send(client, 0x434c, 0x434d, &body, sizeof(body));
}

EXPORT void CAPI2_NetRegApi_SetPlmnSelectRat(struct capi2_client *client, uint8_t manual_rat)
{
    NetRegApi_SetPlmnSelectRat_Req body = { .manual_rat = manual_rat };
    send(client, 0x4174, 0x4175, &body, sizeof(body));
}

EXPORT void CAPI2_NetRegApi_SetSupportedRATandBand(struct capi2_client *client, int32_t rat1,
                                                   int32_t band1, int32_t rat2, int32_t band2)
{
    NetRegApi_SetSupportedRATandBand_Req body = {
        .rat1 = rat1,
        .band1 = band1,
        .rat2 = rat2,
        .band2 = band2,
    };
    send(client, 0x4022, 0x4023, &body, sizeof(body));
}

EXPORT void CAPI2_NetRegApi_SetTZUpdateMode(struct capi2_client *client, int32_t timeZoneUpdateMode)
{
    NetRegApi_SetTZUpdateMode_Req body = { .timeZoneUpdateMode = timeZoneUpdateMode };
    send(client, 0x46ca, 0x46cb, &body, sizeof(body));
}

EXPORT void CAPI2_PbkApi_SendInfoReq(struct capi2_client *client, int32_t pbk_Id)
{
    PbkApi_SendInfoReq_Req body = { .pbk_Id = pbk_Id };
    send(client, 0x4318, 0x505, &body, sizeof(body));
}

EXPORT void CAPI2_PbkApi_SendReadEntryReq(struct capi2_client *client, int32_t pbk_Id,
                                          uint16_t start_index, uint16_t end_index)
{
    PbkApi_SendReadEntryReq_Req body = {
        .pbk_Id = pbk_Id,
        .start_index = start_index,
        .end_index = end_index,
    };
    send(client, 0x4320, 0x507, &body, sizeof(body));
}

EXPORT void CAPI2_PbkApi_SendUpdateEntryReq(struct capi2_client *client, int32_t pbk_Id,
                                            uint8_t special_fax_num, uint16_t index,
                                            uint8_t type_of_number, const char *number,
                                            int32_t alpha_CODING, uint8_t alpha_size,
                                            const uint8_t *alpha,
                                            const USIM_PBK_EXT_DATA *usim_PBK_EXT_DATA)
{
    PbkApi_SendUpdateEntryReq_Req body = {
        .pbk_Id = pbk_Id,
        .special_fax_num = special_fax_num,
        .index = index,
        .type_of_number = type_of_number,
        .number = (char *)number,
        .alpha_CODING = alpha_CODING,
        .alpha_size = alpha_size,
        .alpha = (uint8_t *)alpha,
        .usim_PBK_EXT_DATA = (USIM_PBK_EXT_DATA *)usim_PBK_EXT_DATA,
    };
    send(client, 0x4324, 0x509, &body, sizeof(body));
}

EXPORT void CAPI2_PbkApi_SendUsimGasInfoReq(struct capi2_client *client, int32_t pbk_Id)
{
    PbkApi_SendUsimGasInfoReq_Req body = { .pbk_Id = pbk_Id };
    send(client, 0x4188, 0x525, &body, sizeof(body));
}

EXPORT void CAPI2_PbkApi_SendUsimGasReadReq(struct capi2_client *client, uint16_t index,
                                            int32_t pbk_Id)
{
    PbkApi_SendUsimGasReadReq_Req body = { .index = index, .pbk_Id = pbk_Id };
    send(client, 0x4182, 0x527, &body, sizeof(body));
}

EXPORT void CAPI2_PbkApi_SendUsimGasUpdateReq(struct capi2_client *client, uint16_t index,
                                              int32_t pbk_Id, int32_t alpha_CODING,
                                              uint8_t alpha_size, const uint8_t *alpha)
{
    PbkApi_SendUsimGasUpdateReq_Req body = {
        .index = index,
        .pbk_Id = pbk_Id,
        .alpha_CODING = alpha_CODING,
        .alpha_size = alpha_size,
        .alpha = (uint8_t *)alpha,
    };
    send(client, 0x4184, 0x529, &body, sizeof(body));
}

EXPORT void CAPI2_PbkApi_SendWriteEntryReq(struct capi2_client *client, int32_t pbk_Id,
                                           uint8_t special_fax_num, uint16_t index,
                                           uint8_t type_of_number, const char *number,
                                           int32_t alpha_CODING, uint8_t alpha_size,
                                           const uint8_t *alpha)
{
    PbkApi_SendWriteEntryReq_Req body = {
        .pbk_Id = pbk_Id,
        .special_fax_num = special_fax_num,
        .index = index,
        .type_of_number = type_of_number,
        .number = (char *)number,
        .alpha_CODING = alpha_CODING,
        .alpha_size = alpha_size,
        .alpha = (uint8_t *)alpha,
    };
    send(client, 0x4322, 0x509, &body, sizeof(body));
}

EXPORT void CAPI2_PchExApi_BuildIpConfigOptions(struct capi2_client *client, const char *username,
                                                const char *password, int32_t ipConfigAuthType)
{
    PchExApi_BuildIpConfigOptions_Req body = {
        .username = (char *)username,
        .password = (char *)password,
        .ipConfigAuthType = ipConfigAuthType,
    };
    send(client, 0x4384, 0x4385, &body, sizeof(body));
}

EXPORT void CAPI2_PchExApi_GetDecodedProtConfig(struct capi2_client *client, uint8_t cid)
{
    PchExApi_GetDecodedProtConfig_Req body = { .cid = cid };
    send(client, 0x4382, 0x4383, &body, sizeof(body));
}

EXPORT void CAPI2_PchExApi_SendPDPActivateReq(struct capi2_client *client, uint8_t cid,
                                              int32_t pchActivateReason,
                                              const PCHProtConfig *pchProtConfig)
{
    PchExApi_SendPDPActivateReq_Req body = {
        .cid = cid,
        .pchActivateReason = pchActivateReason,
        .pchProtConfig = (PCHProtConfig *)pchProtConfig,
    };
    send(client, 0x4342, 0x631, &body, sizeof(body));
}

EXPORT void CAPI2_PchExApi_SendPDPDeactivateReq(struct capi2_client *client, uint8_t cid)
{
    PchExApi_SendPDPDeactivateReq_Req body = { .cid = cid };
    send(client, 0x4346, 0x632, &body, sizeof(body));
}

EXPORT void CAPI2_PdpApi_RejectNWIPDPActivation(struct capi2_client *client,
                                                const PCHPDPAddress *pchpdpAddress,
                                                int32_t pchRejectCause, const PCHAPN *pchapn)
{
    PdpApi_RejectNWIPDPActivation_Req body = {
        .pchpdpAddress = *pchpdpAddress,
        .pchRejectCause = pchRejectCause,
        .pchapn = *pchapn,
    };
    send(client, 0x44e6, 0x44e7, &body, sizeof(body));
}

EXPORT void CAPI2_PdpApi_SetPDPContext(struct capi2_client *client, uint8_t cid, uint8_t numParms,
                                       const uint8_t *pdpType, const uint8_t *apn,
                                       const uint8_t *pdpAddress, uint8_t dComp, uint8_t hComp)
{
    PdpApi_SetPDPContext_Req body = {
        .cid = cid,
        .numParms = numParms,
        .pdpType = (uint8_t *)pdpType,
        .apn = (uint8_t *)apn,
        .pdpAddress = (uint8_t *)pdpAddress,
        .dComp = dComp,
        .hComp = hComp,
    };
    send(client, 0x432e, 0x432f, &body, sizeof(body));
}

EXPORT void CAPI2_PdpApi_SetPDPNWIControlFlag(struct capi2_client *client, uint8_t inFlag)
{
    PdpApi_SetPDPNWIControlFlag_Req body = { .inFlag = inFlag };
    send(client, 0x44ee, 0x44ef, &body, sizeof(body));
}

EXPORT void CAPI2_PhoneCtrlApi_GetRxSignalInfo(struct capi2_client *client)
{
    send(client, 0x4048, 0x4049, NULL, 0);
}

EXPORT void CAPI2_PhoneCtrlApi_GetSystemState(struct capi2_client *client)
{
    send(client, 0x4044, 0x4045, NULL, 0);
}

EXPORT void CAPI2_PhoneCtrlApi_ProcessNoRfReq(struct capi2_client *client)
{
    send(client, 0x4012, 0x4013, NULL, 0);
}

EXPORT void CAPI2_PhoneCtrlApi_ProcessPowerUpReq(struct capi2_client *client)
{
    send(client, 0x4016, 0x4017, NULL, 0);
}

EXPORT void CAPI2_PhoneCtrlApi_SetPagingStatus(struct capi2_client *client, uint8_t status)
{
    PhoneCtrlApi_SetPagingStatus_Req body = { .status = status };
    send(client, 0x46bc, 0x46bd, &body, sizeof(body));
}

EXPORT void CAPI2_PhoneCtrlApi_SetRssiThreshold(struct capi2_client *client,
                                                uint8_t gsm_rxlev_thresold,
                                                uint8_t gsm_rxqual_thresold,
                                                uint8_t umts_rscp_thresold,
                                                uint8_t umts_ecio_thresold)
{
    PhoneCtrlApi_SetRssiThreshold_Req body = {
        .gsm_rxlev_thresold = gsm_rxlev_thresold,
        .gsm_rxqual_thresold = gsm_rxqual_thresold,
        .umts_rscp_thresold = umts_rscp_thresold,
        .umts_ecio_thresold = umts_ecio_thresold,
    };
    send(client, 0x4116, 0x4117, &body, sizeof(body));
}

EXPORT void CAPI2_SYSPARM_GetHSDPAPHYCategory(uint32_t transaction, uint8_t client_id)
{
    struct capi2_client client = { .id = client_id, .number = transaction, .transaction = transaction };
    send(&client, 0x41f4, 0x41f5, NULL, 0);
}

EXPORT void CAPI2_SYSPARM_GetHSUPAPHYCategory(uint32_t transaction, uint8_t client_id)
{
    struct capi2_client client = { .id = client_id, .number = transaction, .transaction = transaction };
    send(&client, 0x420a, 0x420b, NULL, 0);
}

EXPORT void CAPI2_SYSPARM_GetImeiString(struct capi2_client *client, int32_t imei_TYPE)
{
    SYSPARM_GetImeiString_Req body = { .imei_TYPE = imei_TYPE };
    send(client, 0x46f6, 0x46f7, &body, sizeof(body));
}

EXPORT void CAPI2_SYSPARM_GetSWVersion(uint32_t transaction, uint8_t client_id)
{
    struct capi2_client client = { .id = client_id, .number = transaction, .transaction = transaction };
    send(&client, 0x4108, 0x4109, NULL, 0);
}

EXPORT void CAPI2_SYS_SetFilteredEventMask(uint32_t transaction, uint8_t client_id,
                                           const uint16_t *messages, uint8_t count,
                                           int32_t sysFilterEnable)
{
    struct capi2_client client = { .id = client_id, .number = transaction, .transaction = transaction };
    SYS_SetFilteredEventMask_Req body = {
        .messages = (uint16_t *)messages,
        .count = count,
        .sysFilterEnable = sysFilterEnable,
    };
    send(&client, 0x4114, 0x4115, &body, sizeof(body));
}

EXPORT void CAPI2_SatkApi_SendEnvelopeCmdReq(struct capi2_client *client, const uint8_t *data,
                                             uint8_t length)
{
    SatkApi_SendEnvelopeCmdReq_Req body = { .data = (uint8_t *)data, .length = length };
    send(client, 0x43b2, 0x2695, &body, sizeof(body));
}

EXPORT void CAPI2_SatkApi_SendTerminalRspReq(struct capi2_client *client, const uint8_t *data,
                                             uint8_t length)
{
    SatkApi_SendTerminalRspReq_Req body = { .data = (uint8_t *)data, .length = length };
    send(client, 0x43b4, 0x2696, &body, sizeof(body));
}

EXPORT void CAPI2_SatkApi_SetTermProfile(struct capi2_client *client, const uint8_t *data,
                                         uint8_t length)
{
    SatkApi_SetTermProfile_Req body = { .data = (uint8_t *)data, .length = length };
    send(client, 0x43b0, 0x43b1, &body, sizeof(body));
}

EXPORT void CAPI2_SimApi_GetAlsDefaultLine(struct capi2_client *client)
{
    send(client, 0x40d8, 0x40d9, NULL, 0);
}

EXPORT void CAPI2_SimApi_GetCurrentSimVoltage(struct capi2_client *client)
{
    send(client, 0x46d8, 0x46d9, NULL, 0);
}

EXPORT void CAPI2_SimApi_GetHomePlmn(struct capi2_client *client)
{
    send(client, 0x4096, 0x4097, NULL, 0);
}

EXPORT void CAPI2_SimApi_GetIMSI(struct capi2_client *client)
{
    send(client, 0x4090, 0x4091, NULL, 0);
}

EXPORT void CAPI2_SimApi_GetPinStatus(struct capi2_client *client)
{
    send(client, 0x408c, 0x408d, NULL, 0);
}

EXPORT void CAPI2_SimApi_GetRawAtr(struct capi2_client *client)
{
    send(client, 0x4168, 0xc43, NULL, 0);
}

EXPORT void CAPI2_SimApi_IsOperationRestricted(struct capi2_client *client)
{
    send(client, 0x4062, 0x4063, NULL, 0);
}

EXPORT void CAPI2_SimApi_IsPINBlocked(struct capi2_client *client, int32_t chv)
{
    SimApi_IsPINBlocked_Req body = { .chv = chv };
    send(client, 0x4064, 0x4065, &body, sizeof(body));
}

EXPORT void CAPI2_SimApi_IsPINRequired(struct capi2_client *client)
{
    send(client, 0x405a, 0x405b, NULL, 0);
}

EXPORT void CAPI2_SimApi_IsPUKBlocked(struct capi2_client *client, int32_t chv)
{
    SimApi_IsPUKBlocked_Req body = { .chv = chv };
    send(client, 0x4066, 0x4067, &body, sizeof(body));
}

EXPORT void CAPI2_SimApi_IsTestSIM(struct capi2_client *client)
{
    send(client, 0x4058, 0x4059, NULL, 0);
}

EXPORT void CAPI2_SimApi_PowerOnOffCard(struct capi2_client *client, int32_t simPowerOnOff,
                                        int32_t sim_POWER_ON_MODE)
{
    SimApi_PowerOnOffCard_Req body = {
        .simPowerOnOff = simPowerOnOff,
        .sim_POWER_ON_MODE = sim_POWER_ON_MODE,
    };
    send(client, 0x4166, 0xc42, &body, sizeof(body));
}

EXPORT void CAPI2_SimApi_SendChangeChvReq(struct capi2_client *client, int32_t chv,
                                          const CHVString *old_chv, const CHVString *new_chv)
{
    SimApi_SendChangeChvReq_Req body = { .chv = chv, .old_chv = *old_chv, .new_chv = *new_chv };
    send(client, 0x4070, 0xc12, &body, sizeof(body));
}

EXPORT void CAPI2_SimApi_SendCloseSocketReq(struct capi2_client *client, uint8_t socket_id,
                                            uint8_t isGeneric)
{
    SimApi_SendCloseSocketReq_Req body = { .socket_id = socket_id, .isGeneric = isGeneric };
    send(client, 0x40a0, 0xc48, &body, sizeof(body));
}

EXPORT void CAPI2_SimApi_SendGenericApduCmd(struct capi2_client *client, const uint8_t *data,
                                            uint16_t length)
{
    SimApi_SendGenericApduCmd_Req body = { .data = (uint8_t *)data, .length = length };
    send(client, 0x416e, 0xc44, &body, sizeof(body));
}

EXPORT void CAPI2_SimApi_SendOpenSocketReq(struct capi2_client *client, uint8_t isGeneric)
{
    SimApi_SendOpenSocketReq_Req body = { .isGeneric = isGeneric };
    send(client, 0x409a, 0xc45, &body, sizeof(body));
}

EXPORT void CAPI2_SimApi_SendRecordEFileReadReq(struct capi2_client *client, int32_t efile_id,
                                                int32_t dfile_id, uint8_t rec_no, uint8_t length,
                                                uint8_t path_len, const uint16_t *path)
{
    SimApi_SendRecordEFileReadReq_Req body = {
        .efile_id = efile_id,
        .dfile_id = dfile_id,
        .rec_no = rec_no,
        .length = length,
        .path_len = path_len,
        .path = (uint16_t *)path,
    };
    send(client, 0x40b6, 0xc02, &body, sizeof(body));
}

EXPORT void CAPI2_SimApi_SendRemainingPinAttemptReq(struct capi2_client *client)
{
    send(client, 0x40c8, 0xc04, NULL, 0);
}

EXPORT void CAPI2_SimApi_SendSelectAppiReq(struct capi2_client *client, uint8_t socket_id,
                                           const uint8_t *aid, uint8_t aid_len, uint8_t isGeneric)
{
    SimApi_SendSelectAppiReq_Req body = {
        .socket_id = socket_id,
        .aid = (uint8_t *)aid,
        .aid_len = aid_len,
        .isGeneric = isGeneric,
    };
    send(client, 0x409c, 0xc46, &body, sizeof(body));
}

EXPORT void CAPI2_SimApi_SendSetChv1OnOffReq(struct capi2_client *client,
                                             const CHVString *chvString, uint8_t enable_flag)
{
    SimApi_SendSetChv1OnOffReq_Req body = { .chvString = *chvString, .enable_flag = enable_flag };
    send(client, 0x4072, 0xc11, &body, sizeof(body));
}

EXPORT void CAPI2_SimApi_SendSetOperStateReq(struct capi2_client *client, int32_t simOperState,
                                             const CHVString *chvString)
{
    SimApi_SendSetOperStateReq_Req body = { .simOperState = simOperState, .chvString = *chvString };
    send(client, 0x4076, 0xc10, &body, sizeof(body));
}

EXPORT void CAPI2_SimApi_SendUnblockChvReq(struct capi2_client *client, int32_t chv,
                                           const PUKString *pukString, const CHVString *chvString)
{
    SimApi_SendUnblockChvReq_Req body = {
        .chv = chv,
        .pukString = *pukString,
        .chvString = *chvString,
    };
    send(client, 0x4074, 0xc14, &body, sizeof(body));
}

EXPORT void CAPI2_SimApi_SendVerifyChvReq(struct capi2_client *client, int32_t chv,
                                          const CHVString *chvString)
{
    SimApi_SendVerifyChvReq_Req body = { .chv = chv, .chvString = *chvString };
    send(client, 0x406e, 0xc13, &body, sizeof(body));
}

EXPORT void CAPI2_SimApi_SubmitBinaryEFileReadReq(struct capi2_client *client, uint8_t socket_id,
                                                  int32_t efile_id, int32_t dfile_id,
                                                  uint16_t offset, uint16_t length,
                                                  uint8_t path_len, const uint16_t *path)
{
    SimApi_SubmitBinaryEFileReadReq_Req body = {
        .socket_id = socket_id,
        .efile_id = efile_id,
        .dfile_id = dfile_id,
        .offset = offset,
        .length = length,
        .path_len = path_len,
        .path = (uint16_t *)path,
    };
    send(client, 0x40b0, 0xc02, &body, sizeof(body));
}

EXPORT void CAPI2_SimApi_SubmitBinaryEFileUpdateReq(struct capi2_client *client, uint8_t socket_id,
                                                    int32_t efile_id, int32_t dfile_id,
                                                    uint16_t offset, const uint8_t *data,
                                                    uint16_t length, uint8_t path_len,
                                                    const uint16_t *path)
{
    SimApi_SubmitBinaryEFileUpdateReq_Req body = {
        .socket_id = socket_id,
        .efile_id = efile_id,
        .dfile_id = dfile_id,
        .offset = offset,
        .data = (uint8_t *)data,
        .length = length,
        .path_len = path_len,
        .path = (uint16_t *)path,
    };
    send(client, 0x40b8, 0xc03, &body, sizeof(body));
}

EXPORT void CAPI2_SimApi_SubmitRestrictedAccessReq(struct capi2_client *client, uint8_t socket_id,
                                                   int32_t apduCmd, int32_t efile_id,
                                                   int32_t dfile_id, uint8_t p1, uint8_t p2,
                                                   uint8_t p3, uint8_t path_len,
                                                   const uint16_t *path, const uint8_t *data)
{
    SimApi_SubmitRestrictedAccessReq_Req body = {
        .socket_id = socket_id,
        .apduCmd = apduCmd,
        .efile_id = efile_id,
        .dfile_id = dfile_id,
        .p1 = p1,
        .p2 = p2,
        .p3 = p3,
        .path_len = path_len,
        .path = (uint16_t *)path,
        .data = (uint8_t *)data,
    };
    send(client, 0x40e2, 0xc60, &body, sizeof(body));
}

EXPORT void CAPI2_SmsApi_AddCellBroadcastChnlReq(struct capi2_client *client,
                                                 const uint8_t *channels, uint8_t length)
{
    SmsApi_AddCellBroadcastChnlReq_Req body = { .channels = (uint8_t *)channels, .length = length };
    send(client, 0x42be, 0x42bf, &body, sizeof(body));
}

EXPORT void CAPI2_SmsApi_CBAllowAllChnlReq(struct capi2_client *client, uint8_t suspend_filtering)
{
    SmsApi_CBAllowAllChnlReq_Req body = { .suspend_filtering = suspend_filtering };
    send(client, 0x42bc, 0x42bd, &body, sizeof(body));
}

EXPORT void CAPI2_SmsApi_DeleteSmsMsgByIndexReq(struct capi2_client *client, int32_t smsStorage,
                                                uint16_t rec_no)
{
    SmsApi_DeleteSmsMsgByIndexReq_Req body = { .smsStorage = smsStorage, .rec_no = rec_no };
    send(client, 0x42a6, 0xc53, &body, sizeof(body));
}

EXPORT void CAPI2_SmsApi_GetCBMI(struct capi2_client *client)
{
    send(client, 0x42c4, 0x42c5, NULL, 0);
}

EXPORT void CAPI2_SmsApi_GetCbLanguage(struct capi2_client *client)
{
    send(client, 0x42c6, 0x42c7, NULL, 0);
}

EXPORT void CAPI2_SmsApi_GetSMSStorageStatus(struct capi2_client *client, int32_t smsStorage)
{
    SmsApi_GetSMSStorageStatus_Req body = { .smsStorage = smsStorage };
    send(client, 0x42b4, 0x42b5, &body, sizeof(body));
}

EXPORT void CAPI2_SmsApi_GetSMSrvCenterNumber(struct capi2_client *client, uint8_t rec_no)
{
    SmsApi_GetSMSrvCenterNumber_Req body = { .rec_no = rec_no };
    send(client, 0x427c, 0x427d, &body, sizeof(body));
}

EXPORT void CAPI2_SmsApi_ReadSmsMsgReq(struct capi2_client *client, int32_t smsStorage,
                                       uint16_t rec_no)
{
    SmsApi_ReadSmsMsgReq_Req body = { .smsStorage = smsStorage, .rec_no = rec_no };
    send(client, 0x42a8, 0x40a, &body, sizeof(body));
}

EXPORT void CAPI2_SmsApi_RemoveAllCBChnlFromSearchList(struct capi2_client *client)
{
    send(client, 0x42c2, 0x42c3, NULL, 0);
}

EXPORT void CAPI2_SmsApi_RemoveCellBroadcastChnlReq(struct capi2_client *client,
                                                    const uint8_t *channels)
{
    SmsApi_RemoveCellBroadcastChnlReq_Req body = { .channels = (uint8_t *)channels };
    send(client, 0x42c0, 0x42c1, &body, sizeof(body));
}

EXPORT void CAPI2_SmsApi_RetrieveMaxCBChnlLength(struct capi2_client *client)
{
    send(client, 0x415c, 0x415d, NULL, 0);
}

EXPORT void CAPI2_SmsApi_SendAckToNetwork(struct capi2_client *client, int32_t smsMti,
                                          int32_t smsAckNetworkType)
{
    SmsApi_SendAckToNetwork_Req body = { .smsMti = smsMti, .smsAckNetworkType = smsAckNetworkType };
    send(client, 0x42f8, 0x42f9, &body, sizeof(body));
}

EXPORT void CAPI2_SmsApi_SendMemAvailInd(struct capi2_client *client)
{
    send(client, 0x4134, 0x4135, NULL, 0);
}

EXPORT void CAPI2_SmsApi_SendSMSPduReq(struct capi2_client *client, uint8_t length,
                                       const uint8_t *pdu, const Sms_411Addr *sms_411Addr)
{
    SmsApi_SendSMSPduReq_Req body = {
        .length = length,
        .pdu = (uint8_t *)pdu,
        .sms_411Addr = (Sms_411Addr *)sms_411Addr,
    };
    send(client, 0x428a, 0x406, &body, sizeof(body));
}

EXPORT void CAPI2_SmsApi_SendSMSSrvCenterNumberUpdateReq(struct capi2_client *client,
                                                         const SmsAddress *smsAddress,
                                                         uint8_t rec_no)
{
    SmsApi_SendSMSSrvCenterNumberUpdateReq_Req body = {
        .smsAddress = (SmsAddress *)smsAddress,
        .rec_no = rec_no,
    };
    send(client, 0x427a, 0x427b, &body, sizeof(body));
}

EXPORT void CAPI2_SmsApi_SetCellBroadcastMsgTypeReq(struct capi2_client *client, uint8_t mode,
                                                    const uint8_t *channels,
                                                    const uint8_t *languages)
{
    SmsApi_SetCellBroadcastMsgTypeReq_Req body = {
        .mode = mode,
        .channels = (uint8_t *)channels,
        .languages = (uint8_t *)languages,
    };
    send(client, 0x42ba, 0x408, &body, sizeof(body));
}

EXPORT void CAPI2_SmsApi_SetSmsReadStatusChangeMode(struct capi2_client *client, uint8_t mode)
{
    SmsApi_SetSmsReadStatusChangeMode_Req body = { .mode = mode };
    send(client, 0x42e4, 0x42e5, &body, sizeof(body));
}

EXPORT void CAPI2_SmsApi_SetVMIndOnOff(struct capi2_client *client, uint8_t on_off)
{
    SmsApi_SetVMIndOnOff_Req body = { .on_off = on_off };
    send(client, 0x42d4, 0x42d5, &body, sizeof(body));
}

EXPORT void CAPI2_SmsApi_StartCellBroadcastForCMASReq(struct capi2_client *client,
                                                      const MS_MN_CB_MSG_IDS *ms_MN_CB_MSG_IDS,
                                                      const MS_MN_CB_LANGUAGES *ms_MN_CB_LANGUAGES)
{
    SmsApi_StartCellBroadcastForCMASReq_Req body = {
        .ms_MN_CB_MSG_IDS = (MS_MN_CB_MSG_IDS *)ms_MN_CB_MSG_IDS,
        .ms_MN_CB_LANGUAGES = (MS_MN_CB_LANGUAGES *)ms_MN_CB_LANGUAGES,
    };
    send(client, 0x41b4, 0x41b5, &body, sizeof(body));
}

EXPORT void CAPI2_SmsApi_StartMultiSmsTransferReq(struct capi2_client *client)
{
    send(client, 0x42fa, 0x42fb, NULL, 0);
}

EXPORT void CAPI2_SmsApi_StartReceivingCellBroadcastReq(struct capi2_client *client)
{
    send(client, 0x42cc, 0x408, NULL, 0);
}

EXPORT void CAPI2_SmsApi_StopMultiSmsTransferReq(struct capi2_client *client)
{
    send(client, 0x42fc, 0x42fd, NULL, 0);
}

EXPORT void CAPI2_SmsApi_StopReceivingCellBroadcastReq(struct capi2_client *client)
{
    send(client, 0x42ce, 0x408, NULL, 0);
}

EXPORT void CAPI2_SmsApi_WriteSMSPduToSIMSlotReq(struct capi2_client *client, uint8_t length,
                                                 const uint8_t *pdu, int32_t simsmsMesgStatus,
                                                 uint16_t slot)
{
    SmsApi_WriteSMSPduToSIMSlotReq_Req body = {
        .length = length,
        .pdu = (uint8_t *)pdu,
        .simsmsMesgStatus = simsmsMesgStatus,
        .slot = slot,
    };
    send(client, 0x46fe, 0x410, &body, sizeof(body));
}

EXPORT void CAPI2_SsApi_DataReq(struct capi2_client *client, const SsApi_DataReq *request)
{
    send(client, 0x3b32, 0x3b33, &request, sizeof(request));
}

EXPORT void CAPI2_SsApi_SsReleaseReq(struct capi2_client *client, const SsApi_SrvReq *request)
{
    send(client, 0x3b30, 0x3b31, &request, sizeof(request));
}

EXPORT void CAPI2_SsApi_SsSrvReq(struct capi2_client *client, const SsApi_SrvReq *request)
{
    send(client, 0x3b2a, 0x3b2b, &request, sizeof(request));
}

EXPORT void CAPI2_SsApi_UssdSrvReq(struct capi2_client *client, const SsApi_UssdSrvReq *request)
{
    send(client, 0x3b2c, 0x3b2d, &request, sizeof(request));
}
