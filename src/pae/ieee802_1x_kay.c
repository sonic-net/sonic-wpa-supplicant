/*
 * IEEE 802.1X-2010 Key Agreement Protocol of PAE state machine
 * Copyright (c) 2013, Qualcomm Atheros, Inc.
 *
 * This software may be distributed under the terms of the BSD license.
 * See README for more details.
 */

#include <time.h>
#include "includes.h"
#include "inttypes.h"
#include "common.h"
#include "list.h"
#include "eloop.h"
#include "wpabuf.h"
#include "state_machine.h"
#include "l2_packet/l2_packet.h"
#include "common/eapol_common.h"
#include "crypto/aes_wrap.h"
#include "ieee802_1x_cp.h"
#include "ieee802_1x_key.h"
#include "ieee802_1x_kay.h"
#include "ieee802_1x_kay_i.h"
#include "ieee802_1x_secy_ops.h"


#define DEFAULT_SA_KEY_LEN	16
#define DEFAULT_ICV_LEN		16
#define MAX_ICV_LEN		32  /* 32 bytes, 256 bits */

#define PENDING_PN_EXHAUSTION  0x00000000C0000000ULL
#define PENDING_XPN_EXHAUSTION 0xC000000000000000ULL
#define MAX_TOLERANT_PACKET_LOSS 0x0000000040000000ULL

#define MKA_ALIGN_LENGTH(len) (((len) + 0x3) & ~0x3)
#define MKA_DELETE_WAIT_SECONDS \
	((2 * MKA_LIFE_TIME + MKA_SAK_RETIRE_FAILSAFE_TIME + \
	  MKA_HELLO_TIME) / 1000)

/* IEEE Std 802.1X-2010, Table 9-1 - MKA Algorithm Agility */
#define MKA_ALGO_AGILITY_2009 { 0x00, 0x80, 0xC2, 0x01 }
static u8 mka_algo_agility[4] = MKA_ALGO_AGILITY_2009;

/* IEEE802.1AE-2006 Table 14-1 MACsec Cipher Suites */
static struct macsec_ciphersuite cipher_suite_tbl[] = {
	/* GCM-AES-128 */
	{
		.id = CS_ID_GCM_AES_128,
		.name = CS_NAME_GCM_AES_128,
		.capable = MACSEC_CAP_INTEG_AND_CONF_0_30_50,
		.sak_len = DEFAULT_SA_KEY_LEN,
		.pn_exhaustion = PENDING_PN_EXHAUSTION,
		.is_xpn = false,
	},
	/* GCM-AES-256 */
	{
		.id = CS_ID_GCM_AES_256,
		.name = CS_NAME_GCM_AES_256,
		.capable = MACSEC_CAP_INTEG_AND_CONF_0_30_50,
		.sak_len = DEFAULT_SA_KEY_LEN * 2,
		.pn_exhaustion = PENDING_PN_EXHAUSTION,
		.is_xpn = false,
	},
	/* GCM-AES-XPN-128 */
	{
		.id = CS_ID_GCM_AES_XPN_128,
		.name = CS_NAME_GCM_AES_XPN_128,
		.capable = MACSEC_CAP_INTEG_AND_CONF,
		.sak_len = DEFAULT_SA_KEY_LEN,
		.pn_exhaustion = PENDING_XPN_EXHAUSTION,
		.is_xpn = true,
	},
	/* GCM-AES-XPN-256 */
	{
		.id = CS_ID_GCM_AES_XPN_256,
		.name = CS_NAME_GCM_AES_XPN_256,
		.capable = MACSEC_CAP_INTEG_AND_CONF,
		.sak_len = DEFAULT_SA_KEY_LEN * 2,
		.pn_exhaustion = PENDING_XPN_EXHAUSTION,
		.is_xpn = true,
	},
};
#define CS_TABLE_SIZE (ARRAY_SIZE(cipher_suite_tbl))
#define DEFAULT_CS_INDEX  0

static struct mka_alg mka_alg_tbl[] = {
	{
		.parameter = MKA_ALGO_AGILITY_2009,

		.icv_len = DEFAULT_ICV_LEN,

		.cak_trfm = ieee802_1x_cak_aes_cmac,
		.ckn_trfm = ieee802_1x_ckn_aes_cmac,
		.kek_trfm = ieee802_1x_kek_aes_cmac,
		.ick_trfm = ieee802_1x_ick_aes_cmac,
		.icv_hash = ieee802_1x_icv_aes_cmac,
	},
};
#define MKA_ALG_TABLE_SIZE (ARRAY_SIZE(mka_alg_tbl))


static int is_ki_equal(const struct ieee802_1x_mka_ki *ki1,
		       const struct ieee802_1x_mka_ki *ki2)
{
	return os_memcmp(ki1->mi, ki2->mi, MI_LEN) == 0 &&
		ki1->kn == ki2->kn;
}


static void set_mka_param_body_len(void *body, unsigned int len)
{
	struct ieee802_1x_mka_hdr *hdr = body;
	hdr->length = (len >> 8) & 0x0f;
	hdr->length1 = len & 0xff;
}


static unsigned int get_mka_param_body_len(const void *body)
{
	const struct ieee802_1x_mka_hdr *hdr = body;
	return (hdr->length << 8) | hdr->length1;
}


static u8 get_mka_param_body_type(const void *body)
{
	const struct ieee802_1x_mka_hdr *hdr = body;
	return hdr->type;
}


static const char * mi_txt(const u8 *mi)
{
	static char txt[MI_LEN * 2 + 1];

	wpa_snprintf_hex(txt, sizeof(txt), mi, MI_LEN);
	return txt;
}


static const char * ckn_txt(const struct mka_key_name *ckn)
{
	static char txt[MAX_CKN_LEN * 2 + 1];

	wpa_snprintf_hex(txt, sizeof(txt), ckn->name, ckn->len);
	return txt;
}


static const char * sci_txt(const struct ieee802_1x_mka_sci *sci)
{
	static char txt[ETH_ALEN * 3 + 1 + 5 + 1];

	os_snprintf(txt, sizeof(txt), MACSTR "@%u",
		    MAC2STR(sci->addr), be_to_host16(sci->port));
	return txt;
}


static const char * algo_agility_txt(const u8 *algo_agility)
{
	static char txt[4 * 2 + 1];

	wpa_snprintf_hex(txt, sizeof(txt), algo_agility, 4);
	return txt;
}


/**
 * ieee802_1x_kay_get_cipher_suite
 */
static struct macsec_ciphersuite *
ieee802_1x_kay_get_cipher_suite(struct ieee802_1x_mka_participant *participant,
				const u8 *cs_id, unsigned int *idx)
{
	unsigned int i;
	u64 cs;
	be64 _cs;

	os_memcpy(&_cs, cs_id, CS_ID_LEN);
	cs = be_to_host64(_cs);

	for (i = 0; i < CS_TABLE_SIZE; i++) {
		if (cipher_suite_tbl[i].id == cs) {
			*idx = i;
			return &cipher_suite_tbl[i];
		}
	}

	return NULL;
}


/**
 * ieee802_1x_mka_dump_basic_body -
 */
static void
ieee802_1x_mka_dump_basic_body(struct ieee802_1x_mka_basic_body *body)
{
	size_t body_len;

	if (!body)
		return;

	/* IEEE Std 802.1X-2010, Figure 11-8 */
	body_len = get_mka_param_body_len(body);
	wpa_printf(MSG_DEBUG, "MKA Basic Parameter Set");
	wpa_printf(MSG_DEBUG, "\tMKA Version Identifier: %d", body->version);
	wpa_printf(MSG_DEBUG, "\tKey Server Priority: %d", body->priority);
	wpa_printf(MSG_DEBUG, "\tKey Server: %d", body->key_server);
	wpa_printf(MSG_DEBUG, "\tMACsec Desired: %d", body->macsec_desired);
	wpa_printf(MSG_DEBUG, "\tMACsec Capability: %d",
		   body->macsec_capability);
	wpa_printf(MSG_DEBUG, "\tParameter set body length: %zu", body_len);
	wpa_printf(MSG_DEBUG, "\tSCI: %s", sci_txt(&body->actor_sci));
	wpa_printf(MSG_DEBUG, "\tActor's Member Identifier: %s",
		   mi_txt(body->actor_mi));
	wpa_printf(MSG_DEBUG, "\tActor's Message Number: %d",
		   be_to_host32(body->actor_mn));
	wpa_printf(MSG_DEBUG, "\tAlgorithm Agility: %s",
		   algo_agility_txt(body->algo_agility));
	wpa_hexdump(MSG_DEBUG, "\tCAK Name", body->ckn,
		    body_len + MKA_HDR_LEN - sizeof(*body));
}


/**
 * ieee802_1x_mka_dump_peer_body -
 */
static void
ieee802_1x_mka_dump_peer_body(struct ieee802_1x_mka_peer_body *body)
{
	size_t body_len;
	size_t i;
	u8 *mi;
	be32 mn;

	if (body == NULL)
		return;

	/* IEEE Std 802.1X-2010, Figure 11-9 */
	body_len = get_mka_param_body_len(body);
	if (body->type == MKA_LIVE_PEER_LIST) {
		wpa_printf(MSG_DEBUG, "Live Peer List parameter set");
		wpa_printf(MSG_DEBUG, "\tBody Length: %zu", body_len);
	} else if (body->type == MKA_POTENTIAL_PEER_LIST) {
		wpa_printf(MSG_DEBUG, "Potential Peer List parameter set");
		wpa_printf(MSG_DEBUG, "\tBody Length: %zu", body_len);
	}

	for (i = 0; i < body_len; i += MI_LEN + sizeof(mn)) {
		mi = body->peer + i;
		os_memcpy(&mn, mi + MI_LEN, sizeof(mn));
		wpa_printf(MSG_DEBUG, "\tMember Id: %s  Message Number: %d",
			   mi_txt(mi), be_to_host32(mn));
	}
}


/**
 * ieee802_1x_mka_dump_dist_sak_body -
 */
static void
ieee802_1x_mka_dump_dist_sak_body(struct ieee802_1x_mka_dist_sak_body *body)
{
	size_t body_len;
	struct macsec_ciphersuite *cs;
	u8 *wrap_sak;

	if (body == NULL)
		return;

	/* IEEE Std 802.1X-2010, Figure 11-11 and 11-12 */
	body_len = get_mka_param_body_len(body);
	wpa_printf(MSG_DEBUG, "Distributed SAK parameter set");
	wpa_printf(MSG_DEBUG, "\tDistributed AN........: %d", body->dan);
	wpa_printf(MSG_DEBUG, "\tConfidentiality Offset: %d",
		   body->confid_offset);
	wpa_printf(MSG_DEBUG, "\tBody Length...........: %zu", body_len);
	if (!body_len)
		return;

	wpa_printf(MSG_DEBUG, "\tKey Number............: %d",
		   be_to_host32(body->kn));
	if (body_len == 28) {
		cs = &cipher_suite_tbl[DEFAULT_CS_INDEX];
		wrap_sak = body->sak;
	} else {
		unsigned int idx;
		cs = ieee802_1x_kay_get_cipher_suite(NULL, body->sak, &idx);
		wrap_sak = body->sak + CS_ID_LEN;
		if (!cs) {
			wpa_printf(MSG_ERROR,
				   "KaY: I can't support the Cipher Suite advised by key server");
			cs = &cipher_suite_tbl[DEFAULT_CS_INDEX];
			wrap_sak = body->sak;
		}
	}
	wpa_printf(MSG_DEBUG, "\tCipher Suite..........: %s", cs->name);
	wpa_hexdump(MSG_DEBUG, "\tAES Key Wrap of SAK...:", wrap_sak, cs->sak_len);
}


static const char * yes_no(int val)
{
	return val ? "Yes" : "No";
}


/**
 * ieee802_1x_mka_dump_sak_use_body -
 */
static void
ieee802_1x_mka_dump_sak_use_body(struct ieee802_1x_mka_sak_use_body *body)
{
	int body_len;

	if (body == NULL)
		return;

	/* IEEE Std 802.1X-2010, Figure 11-10 */
	body_len = get_mka_param_body_len(body);
	wpa_printf(MSG_DEBUG, "MACsec SAK Use parameter set");
	wpa_printf(MSG_DEBUG, "\tLatest Key AN....: %d", body->lan);
	wpa_printf(MSG_DEBUG, "\tLatest Key Tx....: %s", yes_no(body->ltx));
	wpa_printf(MSG_DEBUG, "\tLatest Key Rx....: %s", yes_no(body->lrx));
	wpa_printf(MSG_DEBUG, "\tOld Key AN.......: %d", body->oan);
	wpa_printf(MSG_DEBUG, "\tOld Key Tx.......: %s", yes_no(body->otx));
	wpa_printf(MSG_DEBUG, "\tOld Key Rx.......: %s", yes_no(body->orx));
	wpa_printf(MSG_DEBUG, "\tPlain Tx.........: %s", yes_no(body->ptx));
	wpa_printf(MSG_DEBUG, "\tPlain Rx.........: %s", yes_no(body->prx));
	wpa_printf(MSG_DEBUG, "\tDelay Protect....: %s",
		   yes_no(body->delay_protect));
	wpa_printf(MSG_DEBUG, "\tBody Length......: %d", body_len);
	if (!body_len)
		return;

	wpa_printf(MSG_DEBUG, "\tKey Server MI....: %s", mi_txt(body->lsrv_mi));
	wpa_printf(MSG_DEBUG, "\tKey Number.......: %u",
		   be_to_host32(body->lkn));
	wpa_printf(MSG_DEBUG, "\tLowest PN........: %u",
		   be_to_host32(body->llpn));
	wpa_printf(MSG_DEBUG, "\tOld Key Server MI: %s", mi_txt(body->osrv_mi));
	wpa_printf(MSG_DEBUG, "\tOld Key Number...: %u",
		   be_to_host32(body->okn));
	wpa_printf(MSG_DEBUG, "\tOld Lowest PN....: %u",
		   be_to_host32(body->olpn));
}


/**
 * ieee802_1x_kay_get_participant -
 */
static struct ieee802_1x_mka_participant *
ieee802_1x_kay_get_participant(struct ieee802_1x_kay *kay, const u8 *ckn,
			       size_t len)
{
	struct ieee802_1x_mka_participant *participant;

	dl_list_for_each(participant, &kay->participant_list,
			 struct ieee802_1x_mka_participant, list) {
		if (participant->ckn.len == len &&
		    os_memcmp(participant->ckn.name, ckn,
			      participant->ckn.len) == 0)
			return participant;
	}

	wpa_printf(MSG_DEBUG, "KaY: participant is not found");

	return NULL;
}


static void ieee802_1x_kay_deferred_rekey(void *eloop_ctx, void *timeout_ctx);
static void ieee802_1x_kay_arm_deferred_rekey(struct ieee802_1x_kay *kay);


/**
 * ieee802_1x_kay_set_principal_participant - Set the CP-owning participant
 *
 * The principal supplies authenticated key agreement to the port's CP.
 * Installed SAKs remain owned by the port across CA changes.
 */
static void
ieee802_1x_kay_set_principal_participant(
	struct ieee802_1x_kay *kay,
	struct ieee802_1x_mka_participant *participant)
{
	struct ieee802_1x_kay_peer *peer;

	struct ieee802_1x_mka_participant *previous = kay->principal_participant;

	if (previous == participant)
		return;

	/* Keep candidate RX across the move: local TX does not tell us
	 * whether the peer is already using this SAK. */
	if (participant && kay->principal_participant &&
	    kay->principal_participant->is_key_server && kay->new_key)
		kay->new_key->carried_across_ca = true;

	if (participant && kay->principal_participant) {
		participant->to_use_sak = kay->principal_participant->to_use_sak;
		participant->advised_desired =
			kay->principal_participant->advised_desired;
		participant->advised_capability =
			kay->principal_participant->advised_capability;
	}

	/* Drop any deferred rekey left on the outgoing principal: if this CA is
	 * re-promoted, the stale request would rekey a CA that has not settled.
	 * The incoming principal arms its own in reconcile_principal(). */
	if (kay->principal_participant) {
		ieee802_1x_cp_cancel_transmit_timeout(kay->cp);
		kay->principal_participant->new_sak = false;
		kay->principal_participant->to_dist_sak = false;
	}

	kay->principal_participant = participant;
	ieee802_1x_cp_set_allreceiving(kay->cp, false);
	ieee802_1x_cp_set_all_transmitting(kay->cp, false);
	ieee802_1x_cp_set_servertransmitting(kay->cp, false);
	if (participant) {
		dl_list_for_each(peer, &participant->live_peers,
				 struct ieee802_1x_kay_peer, list) {
			peer->sak_used = peer->sak_txed = false;
			peer->old_sak_txed = false;
		}
	}
	kay->principal_changed = true;
	wpa_printf(MSG_INFO,
		   "KaY: %s: Principal CA changed (from=%s to=%s)",
		   kay->if_name,
		   !previous ? "none" : previous->is_primary ? "primary" : "fallback",
		   !participant ? "none" :
		   participant->is_primary ? "primary" : "fallback");
}


/**
 * ieee802_1x_kay_get_primary_participant - Find the port's primary CA
 */
struct ieee802_1x_mka_participant *
ieee802_1x_kay_get_primary_participant(struct ieee802_1x_kay *kay)
{
	struct ieee802_1x_mka_participant *p;

	if (!kay)
		return NULL;

	dl_list_for_each(p, &kay->participant_list,
			 struct ieee802_1x_mka_participant, list) {
		if (p->is_primary)
			return p;
	}

	return NULL;
}


/**
 * ieee802_1x_kay_set_participant_primary - Mark the privileged CA on a port
 *
 * A port has a single primary, so promoting a second one is refused rather
 * than silently demoting the incumbent - which of the two owns the port would
 * otherwise fall out of participant list order.
 *
 * Returns 0 on success, -1 if the port already has a different primary.
 */
int ieee802_1x_kay_set_participant_primary(
	struct ieee802_1x_mka_participant *participant, bool primary)
{
	struct ieee802_1x_mka_participant *cur;

	if (!participant)
		return -1;

	if (primary) {
		cur = ieee802_1x_kay_get_primary_participant(participant->kay);
		if (cur && cur != participant) {
			wpa_printf(MSG_INFO,
				   "KaY: The port already has a primary CA");
			return -1;
		}
	}

	participant->is_primary = primary;
	return 0;
}


/**
 * ieee802_1x_kay_get_principal_participant -
 */
static struct ieee802_1x_mka_participant *
ieee802_1x_kay_get_principal_participant(struct ieee802_1x_kay *kay)
{
	return kay->principal_participant;
}


/**
 * ieee802_1x_kay_is_principal_participant - Is this the CP-owning participant?
 */
static bool
ieee802_1x_kay_is_principal_participant(
	struct ieee802_1x_kay *kay,
	const struct ieee802_1x_mka_participant *participant)
{
	return participant && kay->principal_participant == participant;
}


/**
 * ieee802_1x_kay_principal_or_self - Participant reporting SecY state
 *
 * SAK Use is present in every actor's MKPDUs once the shared SecY is using a
 * SAK. Only the principal actor encodes the shared key state; other actors
 * send a full-length SAK Use body with those fields clear (802.1X-2020 12.2).
 */
static struct ieee802_1x_mka_participant *
ieee802_1x_kay_principal_or_self(struct ieee802_1x_mka_participant *participant)
{
	struct ieee802_1x_mka_participant *owner =
		ieee802_1x_kay_get_principal_participant(participant->kay);

	return owner ? owner : participant;
}


static struct ieee802_1x_kay_peer * get_peer_mi(struct dl_list *peers,
						const u8 *mi)
{
	struct ieee802_1x_kay_peer *peer;

	dl_list_for_each(peer, peers, struct ieee802_1x_kay_peer, list) {
		if (os_memcmp(peer->mi, mi, MI_LEN) == 0)
			return peer;
	}

	return NULL;
}


/**
 * ieee802_1x_kay_get_potential_peer
 */
static struct ieee802_1x_kay_peer *
ieee802_1x_kay_get_potential_peer(
	struct ieee802_1x_mka_participant *participant, const u8 *mi)
{
	return get_peer_mi(&participant->potential_peers, mi);
}


/**
 * ieee802_1x_kay_get_live_peer
 */
static struct ieee802_1x_kay_peer *
ieee802_1x_kay_get_live_peer(struct ieee802_1x_mka_participant *participant,
			     const u8 *mi)
{
	return get_peer_mi(&participant->live_peers, mi);
}


/**
 * ieee802_1x_kay_is_in_potential_peer
 */
static bool
ieee802_1x_kay_is_in_potential_peer(
	struct ieee802_1x_mka_participant *participant, const u8 *mi)
{
	return ieee802_1x_kay_get_potential_peer(participant, mi) != NULL;
}


/**
 * ieee802_1x_kay_is_in_live_peer
 */
static bool
ieee802_1x_kay_is_in_live_peer(
	struct ieee802_1x_mka_participant *participant, const u8 *mi)
{
	return ieee802_1x_kay_get_live_peer(participant, mi) != NULL;
}


/**
 * ieee802_1x_kay_get_peer
 */
static struct ieee802_1x_kay_peer *
ieee802_1x_kay_get_peer(struct ieee802_1x_mka_participant *participant,
			const u8 *mi)
{
	struct ieee802_1x_kay_peer *peer;

	peer = ieee802_1x_kay_get_live_peer(participant, mi);
	if (peer)
		return peer;

	return ieee802_1x_kay_get_potential_peer(participant, mi);
}


u64 mka_sci_u64(struct ieee802_1x_mka_sci *sci)
{
	struct ieee802_1x_mka_sci tmp;

	os_memcpy(tmp.addr, sci->addr, ETH_ALEN);
	tmp.port = sci->port;

	return *((u64 *) &tmp);
}


static bool sci_equal(const struct ieee802_1x_mka_sci *a,
		      const struct ieee802_1x_mka_sci *b)
{
	return os_memcmp(a, b, sizeof(struct ieee802_1x_mka_sci)) == 0;
}


/**
 * ieee802_1x_kay_get_peer_sci
 */
static struct ieee802_1x_kay_peer *
ieee802_1x_kay_get_peer_sci(struct ieee802_1x_mka_participant *participant,
			    const struct ieee802_1x_mka_sci *sci)
{
	struct ieee802_1x_kay_peer *peer;

	dl_list_for_each(peer, &participant->live_peers,
			 struct ieee802_1x_kay_peer, list) {
		if (sci_equal(&peer->sci, sci))
			return peer;
	}

	dl_list_for_each(peer, &participant->potential_peers,
			 struct ieee802_1x_kay_peer, list) {
		if (sci_equal(&peer->sci, sci))
			return peer;
	}

	return NULL;
}


static void ieee802_1x_kay_use_data_key(struct data_key *pkey);

/**
 * ieee802_1x_kay_init_receive_sa -
 */
static struct receive_sa *
ieee802_1x_kay_init_receive_sa(struct receive_sc *psc, u8 an, u32 lowest_pn,
			       struct data_key *key)
{
	struct receive_sa *psa;

	if (!psc || !key)
		return NULL;

	psa = os_zalloc(sizeof(*psa));
	if (!psa) {
		wpa_printf(MSG_ERROR, "%s: out of memory", __func__);
		return NULL;
	}

	ieee802_1x_kay_use_data_key(key);
	psa->pkey = key;
	psa->lowest_pn = lowest_pn;
	psa->next_pn = lowest_pn;
	psa->an = an;
	psa->sc = psc;

	os_get_time(&psa->created_time);
	psa->in_use = false;

	dl_list_add(&psc->sa_list, &psa->list);
	wpa_printf(MSG_DEBUG,
		   "KaY: Create receive SA(an: %hhu lowest_pn: %u) of SC",
		   an, lowest_pn);

	return psa;
}


static void ieee802_1x_kay_deinit_data_key(struct data_key *pkey);

/**
 * ieee802_1x_kay_deinit_receive_sa -
 */
static void ieee802_1x_kay_deinit_receive_sa(struct receive_sa *psa)
{
	ieee802_1x_kay_deinit_data_key(psa->pkey);
	psa->pkey = NULL;
	wpa_printf(MSG_DEBUG,
		   "KaY: Delete receive SA(an: %hhu) of SC",
		   psa->an);
	dl_list_del(&psa->list);
	os_free(psa);
}


/**
 * ieee802_1x_kay_init_receive_sc -
 */
static struct receive_sc *
ieee802_1x_kay_init_receive_sc(const struct ieee802_1x_mka_sci *psci)
{
	struct receive_sc *psc;

	if (!psci)
		return NULL;

	psc = os_zalloc(sizeof(*psc));
	if (!psc) {
		wpa_printf(MSG_ERROR, "%s: out of memory", __func__);
		return NULL;
	}

	os_memcpy(&psc->sci, psci, sizeof(psc->sci));

	os_get_time(&psc->created_time);
	psc->receiving = false;

	dl_list_init(&psc->sa_list);
	wpa_printf(MSG_DEBUG, "KaY: Create receive SC: SCI %s",
		   sci_txt(&psc->sci));

	return psc;
}


static void ieee802_1x_delete_receive_sa(struct ieee802_1x_kay *kay,
					 struct receive_sa *sa)
{
	secy_disable_receive_sa(kay, sa);
	secy_delete_receive_sa(kay, sa);
	ieee802_1x_kay_deinit_receive_sa(sa);
}


/**
 * ieee802_1x_kay_deinit_receive_sc -
 **/
static void
ieee802_1x_kay_deinit_receive_sc(
	struct ieee802_1x_kay *kay, struct receive_sc *psc)
{
	struct receive_sa *psa, *pre_sa;

	wpa_printf(MSG_DEBUG, "KaY: Delete receive SC");
	dl_list_for_each_safe(psa, pre_sa, &psc->sa_list, struct receive_sa,
			      list)
		ieee802_1x_delete_receive_sa(kay, psa);

	dl_list_del(&psc->list);
	secy_delete_receive_sc(kay, psc);
	os_free(psc);
}


static void ieee802_1x_kay_dump_peer(struct ieee802_1x_kay_peer *peer)
{
	wpa_printf(MSG_DEBUG, "\tMI: %s  MN: %d  SCI: %s",
		   mi_txt(peer->mi), peer->mn, sci_txt(&peer->sci));
}


/**
 * ieee802_1x_kay_find_receive_sc - Find a receive SC by SCI on the KaY
 */
static struct receive_sc *
ieee802_1x_kay_find_receive_sc(struct ieee802_1x_kay *kay,
			       const struct ieee802_1x_mka_sci *sci)
{
	struct receive_sc *rxsc;

	dl_list_for_each(rxsc, &kay->rxsc_list, struct receive_sc, list) {
		if (sci_equal(&rxsc->sci, sci))
			return rxsc;
	}

	return NULL;
}


/**
 * ieee802_1x_kay_ref_receive_sc - Reference (find-or-create) a receive SC
 *
 * The receive SC is SecY state shared by all CAs on the port. The first CA to
 * see a given peer SCI creates the hardware SC; a fallback CA over the same
 * link just bumps the reference count. Returns 0 on success, -1 on failure.
 */
static int
ieee802_1x_kay_ref_receive_sc(struct ieee802_1x_kay *kay,
			      const struct ieee802_1x_mka_sci *sci)
{
	struct receive_sc *rxsc, *new_rxsc;
	bool found = false;

	rxsc = ieee802_1x_kay_find_receive_sc(kay, sci);
	if (rxsc) {
		rxsc->refcnt++;
		return 0;
	}

	new_rxsc = ieee802_1x_kay_init_receive_sc(sci);
	if (!new_rxsc)
		return -1;

	if (secy_create_receive_sc(kay, new_rxsc)) {
		os_free(new_rxsc);
		return -1;
	}
	new_rxsc->refcnt = 1;

	/* Keep rxsc_list sorted by SCI */
	dl_list_for_each(rxsc, &kay->rxsc_list, struct receive_sc, list) {
		if (os_memcmp(&new_rxsc->sci, &rxsc->sci,
			      sizeof(struct ieee802_1x_mka_sci)) > 0) {
			dl_list_add(&rxsc->list, &new_rxsc->list);
			found = true;
			break;
		}
	}
	if (!found)
		dl_list_add(&kay->rxsc_list, &new_rxsc->list);

	return 0;
}


/**
 * ieee802_1x_kay_deref_receive_sc - Drop a reference to a receive SC
 *
 * Frees the hardware receive SC (and its SAs) only when the last CA that
 * referenced the peer SCI drops it.
 */
static void
ieee802_1x_kay_deref_receive_sc(struct ieee802_1x_kay *kay,
				const struct ieee802_1x_mka_sci *sci)
{
	struct receive_sc *rxsc;

	rxsc = ieee802_1x_kay_find_receive_sc(kay, sci);
	if (!rxsc)
		return;

	if (--rxsc->refcnt > 0)
		return;

	ieee802_1x_kay_deinit_receive_sc(kay, rxsc);
}


static struct ieee802_1x_kay_peer *
ieee802_1x_kay_create_peer(const u8 *mi, u32 mn)
{
	struct ieee802_1x_kay_peer *peer;

	peer = os_zalloc(sizeof(*peer));
	if (!peer) {
		wpa_printf(MSG_ERROR, "KaY-%s: out of memory", __func__);
		return NULL;
	}

	os_memcpy(peer->mi, mi, MI_LEN);
	peer->mn = mn;
	peer->expire = time(NULL) + MKA_LIFE_TIME / 1000;
	peer->sak_used = false;
	peer->sak_txed = false;

	return peer;
}


/**
 * ieee802_1x_kay_create_live_peer
 */
static struct ieee802_1x_kay_peer *
ieee802_1x_kay_create_live_peer(struct ieee802_1x_mka_participant *participant,
				const u8 *mi, u32 mn)
{
	struct ieee802_1x_kay_peer *peer;

	peer = ieee802_1x_kay_create_peer(mi, mn);
	if (!peer)
		return NULL;

	os_memcpy(&peer->sci, &participant->current_peer_sci,
		  sizeof(peer->sci));

	if (ieee802_1x_kay_ref_receive_sc(participant->kay, &peer->sci) < 0) {
		os_free(peer);
		return NULL;
	}
	dl_list_add(&participant->live_peers, &peer->list);

	wpa_printf(MSG_DEBUG, "KaY: Live peer created");
	ieee802_1x_kay_dump_peer(peer);

	return peer;
}


/**
 * ieee802_1x_kay_create_potential_peer
 */
static struct ieee802_1x_kay_peer *
ieee802_1x_kay_create_potential_peer(
	struct ieee802_1x_mka_participant *participant, const u8 *mi, u32 mn)
{
	struct ieee802_1x_kay_peer *peer;

	peer = ieee802_1x_kay_create_peer(mi, mn);
	if (!peer)
		return NULL;

	dl_list_add(&participant->potential_peers, &peer->list);

	wpa_printf(MSG_DEBUG, "KaY: Potential peer created");
	ieee802_1x_kay_dump_peer(peer);

	return peer;
}


/**
 * ieee802_1x_kay_move_live_peer
 */
static struct ieee802_1x_kay_peer *
ieee802_1x_kay_move_live_peer(struct ieee802_1x_mka_participant *participant,
			      u8 *mi, u32 mn)
{
	struct ieee802_1x_kay_peer *peer;

	peer = ieee802_1x_kay_get_potential_peer(participant, mi);
	if (!peer)
		return NULL;

	os_memcpy(&peer->sci, &participant->current_peer_sci,
		  sizeof(peer->sci));
	peer->mn = mn;
	peer->expire = time(NULL) + MKA_LIFE_TIME / 1000;

	wpa_printf(MSG_DEBUG, "KaY: Move potential peer to live peer");
	ieee802_1x_kay_dump_peer(peer);

	if (ieee802_1x_kay_ref_receive_sc(participant->kay, &peer->sci) < 0) {
		wpa_printf(MSG_ERROR, "KaY: Can't create SC, discard peer");
		dl_list_del(&peer->list);
		os_free(peer);
		return NULL;
	}
	dl_list_del(&peer->list);
	dl_list_add_tail(&participant->live_peers, &peer->list);

	return peer;
}



/**
 *  ieee802_1x_mka_basic_body_present -
 */
static bool
ieee802_1x_mka_basic_body_present(
	struct ieee802_1x_mka_participant *participant)
{
	return true;
}


/**
 * ieee802_1x_mka_basic_body_length -
 */
static int
ieee802_1x_mka_basic_body_length(struct ieee802_1x_mka_participant *participant)
{
	int length;

	length = sizeof(struct ieee802_1x_mka_basic_body);
	length += participant->ckn.len;
	return MKA_ALIGN_LENGTH(length);
}


/**
 * ieee802_1x_mka_encode_basic_body
 */
static int
ieee802_1x_mka_encode_basic_body(
	struct ieee802_1x_mka_participant *participant,
	struct wpabuf *buf)
{
	struct ieee802_1x_mka_basic_body *body;
	struct ieee802_1x_kay *kay = participant->kay;
	unsigned int length = sizeof(struct ieee802_1x_mka_basic_body);

	length += participant->ckn.len;
	body = wpabuf_put(buf, MKA_ALIGN_LENGTH(length));

	body->version = kay->mka_version;
	body->priority = kay->actor_priority;
	/* The Key Server flag is set if and only if the participant has not
	 * decided that another participant is or will be the Key Server. */
	if (participant->is_elected)
		body->key_server = participant->is_key_server;
	else
		body->key_server = participant->can_be_key_server;

	body->macsec_desired = kay->macsec_desired;
	body->macsec_capability = kay->macsec_capable;
	set_mka_param_body_len(body, length - MKA_HDR_LEN);

	os_memcpy(body->actor_sci.addr, kay->actor_sci.addr,
		  sizeof(kay->actor_sci.addr));
	body->actor_sci.port = kay->actor_sci.port;

	os_memcpy(body->actor_mi, participant->mi, sizeof(body->actor_mi));
	participant->mn = participant->mn + 1;
	body->actor_mn = host_to_be32(participant->mn);
	os_memcpy(body->algo_agility, kay->algo_agility,
		  sizeof(body->algo_agility));

	os_memcpy(body->ckn, participant->ckn.name, participant->ckn.len);

	ieee802_1x_mka_dump_basic_body(body);

	return 0;
}


static bool
reset_participant_mi(struct ieee802_1x_mka_participant *participant)
{
	if (os_get_random(participant->mi, sizeof(participant->mi)) < 0)
		return false;
	participant->mn = 0;

	return true;
}


/**
 * ieee802_1x_mka_decode_basic_body -
 */
static struct ieee802_1x_mka_participant *
ieee802_1x_mka_decode_basic_body(struct ieee802_1x_kay *kay, const u8 *mka_msg,
				 size_t msg_len)
{
	struct ieee802_1x_mka_participant *participant;
	const struct ieee802_1x_mka_basic_body *body;
	struct ieee802_1x_kay_peer *peer;
	size_t ckn_len;
	size_t body_len;

	body = (const struct ieee802_1x_mka_basic_body *) mka_msg;

	if (body->version > MKA_VERSION_ID) {
		wpa_printf(MSG_DEBUG,
			   "KaY: Peer's version(%d) greater than MKA current version(%d)",
			   body->version, MKA_VERSION_ID);
	}
	if (kay->is_obliged_key_server && body->key_server) {
		wpa_printf(MSG_DEBUG, "KaY: I must be key server - ignore MKPDU claiming to be from a key server");
		return NULL;
	}

	body_len = get_mka_param_body_len(body);
	if (body_len < sizeof(struct ieee802_1x_mka_basic_body) - MKA_HDR_LEN) {
		wpa_printf(MSG_DEBUG, "KaY: Too small body length %zu",
			   body_len);
		return NULL;
	}
	ckn_len = body_len -
	    (sizeof(struct ieee802_1x_mka_basic_body) - MKA_HDR_LEN);
	participant = ieee802_1x_kay_get_participant(kay, body->ckn, ckn_len);
	if (!participant) {
		wpa_printf(MSG_DEBUG,
			   "KaY: Peer is not included in my CA - ignore MKPDU");
		return NULL;
	}

	/* If the peer's MI is my MI, I will choose new MI */
	if (os_memcmp(body->actor_mi, participant->mi, MI_LEN) == 0) {
		if (!reset_participant_mi(participant))
			return NULL;
		wpa_printf(MSG_DEBUG,
			   "KaY: Peer using my MI - selected a new random MI: %s",
			   mi_txt(participant->mi));
	}

	os_memcpy(participant->current_peer_id.mi, body->actor_mi, MI_LEN);
	participant->current_peer_id.mn = body->actor_mn;
	os_memcpy(participant->current_peer_sci.addr, body->actor_sci.addr,
		  sizeof(participant->current_peer_sci.addr));
	participant->current_peer_sci.port = body->actor_sci.port;

	/* handler peer */
	peer = ieee802_1x_kay_get_peer(participant, body->actor_mi);
	if (!peer) {
		/* Check duplicated SCI
		 *
		 * A duplicated SCI indicates either an active attacker or
		 * a valid peer whose MI is being changed. The latter scenario
		 * is more likely because to have gotten this far the received
		 * MKPDU must have had a valid ICV, indicating the peer holds
		 * the same CAK as our participant.
		 *
		 * Before creating a new peer object for the new MI we must
		 * clean up the resources (SCs and SAs) associated with the
		 * old peer. An easy way to do this is to ignore MKPDUs with
		 * the new MI's for now and just wait for the old peer to
		 * time out and clean itself up (within MKA_LIFE_TIME).
		 *
		 * This method is preferable to deleting the old peer here
		 * and now and continuing on with processing because if this
		 * MKPDU is from an attacker it's better to ignore the MKPDU
		 * than to process it (and delete a valid peer as well).
		 */
		peer = ieee802_1x_kay_get_peer_sci(participant,
						   &body->actor_sci);
		if (peer) {
			time_t new_expire;

			wpa_printf(MSG_WARNING,
				   "KaY: duplicated SCI detected - maybe active attacker or peer selected new MI - ignore MKPDU");
			/* Reduce timeout to speed up this process but left the
			 * chance for old one to prove aliveness. */
			new_expire = time(NULL) + MKA_HELLO_TIME * 1.5 / 1000;
			if (peer->expire > new_expire)
				peer->expire = new_expire;
			return NULL;
		}

		peer = ieee802_1x_kay_create_potential_peer(
			participant, body->actor_mi,
			be_to_host32(body->actor_mn));
		if (!peer) {
			wpa_printf(MSG_DEBUG,
				   "KaY: No potential peer entry found - ignore MKPDU");
			return NULL;
		}

		peer->macsec_desired = body->macsec_desired;
		peer->macsec_capability = body->macsec_capability;
		peer->is_key_server = body->key_server;
		peer->key_server_priority = body->priority;
	} else if (peer->mn < be_to_host32(body->actor_mn)) {
		peer->mn = be_to_host32(body->actor_mn);
		peer->macsec_desired = body->macsec_desired;
		peer->macsec_capability = body->macsec_capability;
		peer->is_key_server = body->key_server;
		peer->key_server_priority = body->priority;
	} else {
		wpa_printf(MSG_WARNING,
			   "KaY: The peer MN did not increase - ignore MKPDU");
		return NULL;
	}

	return participant;
}


/**
 * ieee802_1x_mka_live_peer_body_present
 */
static bool
ieee802_1x_mka_live_peer_body_present(
	struct ieee802_1x_mka_participant *participant)
{
	return !dl_list_empty(&participant->live_peers);
}


/**
 * ieee802_1x_kay_get_live_peer_length
 */
static int
ieee802_1x_mka_get_live_peer_length(
	struct ieee802_1x_mka_participant *participant)
{
	int len = MKA_HDR_LEN;
	struct ieee802_1x_kay_peer *peer;

	dl_list_for_each(peer, &participant->live_peers,
			 struct ieee802_1x_kay_peer, list)
		len += sizeof(struct ieee802_1x_mka_peer_id);

	return MKA_ALIGN_LENGTH(len);
}


/**
 * ieee802_1x_mka_encode_live_peer_body -
 */
static int
ieee802_1x_mka_encode_live_peer_body(
	struct ieee802_1x_mka_participant *participant,
	struct wpabuf *buf)
{
	struct ieee802_1x_mka_peer_body *body;
	struct ieee802_1x_kay_peer *peer;
	unsigned int length;
	struct ieee802_1x_mka_peer_id *body_peer;

	length = ieee802_1x_mka_get_live_peer_length(participant);
	body = wpabuf_put(buf, sizeof(struct ieee802_1x_mka_peer_body));

	body->type = MKA_LIVE_PEER_LIST;
	set_mka_param_body_len(body, length - MKA_HDR_LEN);

	dl_list_for_each(peer, &participant->live_peers,
			 struct ieee802_1x_kay_peer, list) {
		body_peer = wpabuf_put(buf,
				       sizeof(struct ieee802_1x_mka_peer_id));
		os_memcpy(body_peer->mi, peer->mi, MI_LEN);
		body_peer->mn = host_to_be32(peer->mn);
	}

	ieee802_1x_mka_dump_peer_body(body);
	return 0;
}

/**
 * ieee802_1x_mka_potential_peer_body_present
 */
static bool
ieee802_1x_mka_potential_peer_body_present(
	struct ieee802_1x_mka_participant *participant)
{
	return !dl_list_empty(&participant->potential_peers);
}


/**
 * ieee802_1x_kay_get_potential_peer_length
 */
static int
ieee802_1x_mka_get_potential_peer_length(
	struct ieee802_1x_mka_participant *participant)
{
	int len = MKA_HDR_LEN;
	struct ieee802_1x_kay_peer *peer;

	dl_list_for_each(peer, &participant->potential_peers,
			 struct ieee802_1x_kay_peer, list)
		len += sizeof(struct ieee802_1x_mka_peer_id);

	return MKA_ALIGN_LENGTH(len);
}


/**
 * ieee802_1x_mka_encode_potential_peer_body -
 */
static int
ieee802_1x_mka_encode_potential_peer_body(
	struct ieee802_1x_mka_participant *participant,
	struct wpabuf *buf)
{
	struct ieee802_1x_mka_peer_body *body;
	struct ieee802_1x_kay_peer *peer;
	unsigned int length;
	struct ieee802_1x_mka_peer_id *body_peer;

	length = ieee802_1x_mka_get_potential_peer_length(participant);
	body = wpabuf_put(buf, sizeof(struct ieee802_1x_mka_peer_body));

	body->type = MKA_POTENTIAL_PEER_LIST;
	set_mka_param_body_len(body, length - MKA_HDR_LEN);

	dl_list_for_each(peer, &participant->potential_peers,
			 struct ieee802_1x_kay_peer, list) {
		body_peer = wpabuf_put(buf,
				       sizeof(struct ieee802_1x_mka_peer_id));
		os_memcpy(body_peer->mi, peer->mi, MI_LEN);
		body_peer->mn = host_to_be32(peer->mn);
	}

	ieee802_1x_mka_dump_peer_body(body);
	return 0;
}


/**
 * ieee802_1x_mka_i_in_peerlist -
 */
static bool
ieee802_1x_mka_i_in_peerlist(struct ieee802_1x_mka_participant *participant,
			     const u8 *mka_msg, size_t msg_len)
{
	struct ieee802_1x_mka_hdr *hdr;
	size_t body_len;
	size_t left_len;
	u8 body_type;
	const u8 *pos;
	size_t i;

	for (pos = mka_msg, left_len = msg_len;
	     left_len > MKA_HDR_LEN + DEFAULT_ICV_LEN;
	     left_len -= MKA_ALIGN_LENGTH(body_len) + MKA_HDR_LEN,
		     pos += MKA_ALIGN_LENGTH(body_len) + MKA_HDR_LEN) {
		hdr = (struct ieee802_1x_mka_hdr *) pos;
		body_len = get_mka_param_body_len(hdr);
		body_type = get_mka_param_body_type(hdr);

		if (left_len < (MKA_HDR_LEN + MKA_ALIGN_LENGTH(body_len) + DEFAULT_ICV_LEN)) {
			wpa_printf(MSG_ERROR,
				   "KaY: MKA Peer Packet Body Length (%zu bytes) is less than the Parameter Set Header Length (%zu bytes) + the Parameter Set Body Length (%zu bytes) + %d bytes of ICV",
				   left_len, MKA_HDR_LEN,
				   MKA_ALIGN_LENGTH(body_len),
				   DEFAULT_ICV_LEN);
			return false;
		}

		if (body_type != MKA_LIVE_PEER_LIST &&
		    body_type != MKA_POTENTIAL_PEER_LIST)
			continue;

		if ((body_len % 16) != 0) {
			wpa_printf(MSG_ERROR,
				   "KaY: MKA Peer Packet Body Length (%zu bytes) should be a multiple of 16 octets",
				   body_len);
			continue;
		}

		ieee802_1x_mka_dump_peer_body(
			(struct ieee802_1x_mka_peer_body *)pos);

		for (i = 0; i < body_len;
		     i += sizeof(struct ieee802_1x_mka_peer_id)) {
			const struct ieee802_1x_mka_peer_id *peer_mi;

			peer_mi = (const struct ieee802_1x_mka_peer_id *)
				(pos + MKA_HDR_LEN + i);
			if (os_memcmp(peer_mi->mi, participant->mi,
				      MI_LEN) == 0) {
				u32 mn = be_to_host32(peer_mi->mn);

				wpa_printf(MSG_DEBUG,
					   "KaY: My MI - received MN %u, most recently transmitted MN %u",
					   mn, participant->mn);
				/* IEEE Std 802.1X-2010 is not exactly clear
				 * which values of MN should be accepted here.
				 * It uses "acceptably recent MN" language
				 * without defining what would be acceptable
				 * recent. For now, allow the last two used MN
				 * values (i.e., peer having copied my MI,MN
				 * from either of the last two MKPDUs that I
				 * have sent). */
				if (mn == participant->mn ||
				    (participant->mn > 1 &&
				     mn == participant->mn - 1))
					return true;
			}
		}
	}

	return false;
}


/**
 * ieee802_1x_mka_decode_live_peer_body -
 */
static int ieee802_1x_mka_decode_live_peer_body(
	struct ieee802_1x_mka_participant *participant,
	const u8 *peer_msg, size_t msg_len)
{
	const struct ieee802_1x_mka_hdr *hdr;
	struct ieee802_1x_kay_peer *peer;
	size_t body_len;
	size_t i;
	bool is_included;

	is_included = ieee802_1x_kay_is_in_live_peer(
		participant, participant->current_peer_id.mi);

	hdr = (const struct ieee802_1x_mka_hdr *) peer_msg;
	body_len = get_mka_param_body_len(hdr);
	if (body_len % 16 != 0) {
		wpa_printf(MSG_ERROR,
			   "KaY: MKA Peer Packet Body Length (%zu bytes) should be a multiple of 16 octets",
			   body_len);
		return -1;
	}

	for (i = 0; i < body_len; i += sizeof(struct ieee802_1x_mka_peer_id)) {
		const struct ieee802_1x_mka_peer_id *peer_mi;
		u32 peer_mn;

		peer_mi = (const struct ieee802_1x_mka_peer_id *)
			(peer_msg + MKA_HDR_LEN + i);
		peer_mn = be_to_host32(peer_mi->mn);

		/* it is myself */
		if (os_memcmp(peer_mi, participant->mi, MI_LEN) == 0) {
			/* My message id is used by other participant */
			if (peer_mn > participant->mn &&
			    !reset_participant_mi(participant))
				wpa_printf(MSG_DEBUG, "KaY: Could not update mi");
			continue;
		}

		if (!is_included)
			continue;

		peer = ieee802_1x_kay_get_peer(participant, peer_mi->mi);
		if (peer) {
			peer->mn = peer_mn;
		} else if (!ieee802_1x_kay_create_potential_peer(
				participant, peer_mi->mi, peer_mn)) {
			return -1;
		}
	}

	return 0;
}


/**
 * ieee802_1x_mka_decode_potential_peer_body -
 */
static int
ieee802_1x_mka_decode_potential_peer_body(
	struct ieee802_1x_mka_participant *participant,
	const u8 *peer_msg, size_t msg_len)
{
	const struct ieee802_1x_mka_hdr *hdr;
	size_t body_len;
	size_t i;

	hdr = (const struct ieee802_1x_mka_hdr *) peer_msg;
	body_len = get_mka_param_body_len(hdr);
	if (body_len % 16 != 0) {
		wpa_printf(MSG_ERROR,
			   "KaY: MKA Peer Packet Body Length (%zu bytes) should be a multiple of 16 octets",
			   body_len);
		return -1;
	}

	for (i = 0; i < body_len; i += sizeof(struct ieee802_1x_mka_peer_id)) {
		const struct ieee802_1x_mka_peer_id *peer_mi;
		u32 peer_mn;

		peer_mi = (struct ieee802_1x_mka_peer_id *)
			(peer_msg + MKA_HDR_LEN + i);
		peer_mn = be_to_host32(peer_mi->mn);

		/* it is myself */
		if (os_memcmp(peer_mi, participant->mi, MI_LEN) == 0) {
			/* My message id is used by other participant */
			if (peer_mn > participant->mn &&
			    !reset_participant_mi(participant))
				wpa_printf(MSG_DEBUG, "KaY: Could not update mi");
			continue;
		}
	}

	return 0;
}


/**
 * ieee802_1x_mka_sak_use_body_present
 */
static bool
ieee802_1x_mka_sak_use_body_present(
	struct ieee802_1x_mka_participant *participant)
{
	return ieee802_1x_kay_principal_or_self(participant)->to_use_sak;
}


/**
 * ieee802_1x_mka_get_sak_use_length
 */
static int
ieee802_1x_mka_get_sak_use_length(
	struct ieee802_1x_mka_participant *participant)
{
	int length = MKA_HDR_LEN;

	if (participant->kay->macsec_desired &&
	    ieee802_1x_kay_principal_or_self(participant)->advised_desired)
		length = sizeof(struct ieee802_1x_mka_sak_use_body);

	return MKA_ALIGN_LENGTH(length);
}


/**
 * ieee802_1x_kay_sample_transmit_lpn - Snapshot the LPN to advertise
 *
 * Per IEEE Std 802.1X-2010, Clause 9, a SecY reports the lowest PN it used for
 * transmission "within the last two seconds". That delay comes from reporting
 * the next PN that was read one hello interval ago, so the sampling must happen
 * exactly once per interval, and only yields two seconds if mka_hello_time
 * is 2s.
 *
 * The transmit SC is shared, so the principal samples on behalf of every
 * participant rather than each re-reading the SA and advertising a PN that is
 * only moments old.
 */
static void ieee802_1x_kay_sample_transmit_lpn(struct ieee802_1x_kay *kay)
{
	struct transmit_sa *txsa;

	dl_list_for_each(txsa, &kay->txsc->sa_list, struct transmit_sa, list) {
		/* The lowest acceptable PN is the last transmitted PN, which is
		 * one less than the next transmit PN read an interval ago. */
		txsa->advertised_lpn = txsa->next_pn > 1 ?
			txsa->next_pn - 1 : 1;
		secy_get_transmit_next_pn(kay, txsa);
	}
}


/**
 * ieee802_1x_mka_get_lpn
 */
static u64 ieee802_1x_mka_get_lpn(struct ieee802_1x_kay *kay,
				  const struct ieee802_1x_mka_ki *ki)
{
	struct transmit_sa *txsa;

	dl_list_for_each(txsa, &kay->txsc->sa_list, struct transmit_sa, list) {
		if (is_ki_equal(&txsa->pkey->key_identifier, ki))
			return txsa->advertised_lpn ? txsa->advertised_lpn : 1;
	}

	return 1;
}


/**
 * ieee802_1x_mka_encode_sak_use_body -
 */
static int
ieee802_1x_mka_encode_sak_use_body(
	struct ieee802_1x_mka_participant *participant,
	struct wpabuf *buf)
{
	struct ieee802_1x_mka_sak_use_body *body;
	struct ieee802_1x_kay *kay = participant->kay;
	struct ieee802_1x_mka_participant *owner;
	unsigned int length;
	u64 olpn, llpn;

	owner = ieee802_1x_kay_principal_or_self(participant);

	length = ieee802_1x_mka_get_sak_use_length(participant);
	body = wpabuf_put(buf, length);
	os_memset(body, 0, length);

	body->type = MKA_SAK_USE;
	set_mka_param_body_len(body, length - MKA_HDR_LEN);

	if (length == MKA_HDR_LEN) {
		body->ptx = true;
		body->prx = true;
		body->lan = 0;
		body->lrx = false;
		body->ltx = false;
		body->delay_protect = false;
		return 0;
	}

	/* Plain-text status belongs to the shared SecY. */
	body->ptx = !kay->macsec_protect;
	body->prx = kay->macsec_validate != Strict;

	/* The SAK Use parameter remains present on standby actors, but only the
	 * principal actor reports the shared SecY's key state. */
	if (participant != owner)
		return 0;

	/* data delay protect */
	body->delay_protect = kay->mka_hello_time <= MKA_BOUNDED_HELLO_TIME;

	/* Re-snapshot once per hello interval, on the principal MKPDU only. */
	if (ieee802_1x_kay_is_principal_participant(kay, participant))
		ieee802_1x_kay_sample_transmit_lpn(kay);

	/* lowest accept packet numbers */
	olpn = ieee802_1x_mka_get_lpn(kay, &kay->oki);
	body->olpn = host_to_be32(olpn);
	llpn = ieee802_1x_mka_get_lpn(kay, &kay->lki);
	body->llpn = host_to_be32(llpn);
	/* Only the principal key server drives rekeying; a standby must never
	 * request a new SAK. */
	if (participant == owner && participant->is_key_server) {
		/* The CP will spend most of it's time in RETIRE where only
		 * the old key is populated. Therefore we should be checking
		 * the OLPN most of the time.
		 */
		if (kay->lrx) {
			if (llpn > kay->pn_exhaustion) {
				wpa_printf(MSG_WARNING,
					   "KaY: My LLPN exhaustion");
				participant->new_sak = true;
			}
		} else {
			if (olpn > kay->pn_exhaustion) {
				wpa_printf(MSG_WARNING,
					   "KaY: My OLPN exhaustion");
				participant->new_sak = true;
			}
		}
		if (kay->mka_rekey_period != 0 && kay->dist_time != 0) {
			if ((kay->dist_time + kay->mka_rekey_period) < time(NULL)) {
				participant->new_sak = true;
				wpa_printf(MSG_WARNING,
					"KaY: Rekey period");
			}
		}
	}

	/* latest key: rx, tx, key server member identifier key number */
	body->lan = kay->lan;
	os_memcpy(body->lsrv_mi, kay->lki.mi, sizeof(body->lsrv_mi));
	body->lkn = host_to_be32(kay->lki.kn);
	body->lrx = kay->lrx;
	body->ltx = kay->ltx;

	/* old key: rx, tx, key server member identifier key number */
	body->oan = kay->oan;
	if (kay->oki.kn != 0) {
		body->otx = kay->otx;
		body->orx = kay->orx;
		os_memcpy(body->osrv_mi, kay->oki.mi,
			  sizeof(body->osrv_mi));
		body->okn = host_to_be32(kay->oki.kn);
	} else {
		body->otx = false;
		body->orx = false;
	}

	/* set CP's variable */
	if (body->ltx) {
		kay->tx_enable = true;
		kay->port_enable = true;
	}
	if (body->lrx)
		kay->rx_enable = true;

	ieee802_1x_mka_dump_sak_use_body(body);
	return 0;
}


void ieee802_1x_kay_update_sak_use(struct ieee802_1x_kay *kay)
{
	struct ieee802_1x_mka_participant *participant =
		ieee802_1x_kay_get_principal_participant(kay);
	struct ieee802_1x_kay_peer *peer;
	bool receiving = participant &&
		!dl_list_empty(&participant->live_peers);
	bool transmitting = receiving;
	bool server_transmitting = false;

	if (participant) {
		dl_list_for_each(peer, &participant->live_peers,
				 struct ieee802_1x_kay_peer, list) {
			bool fresh = peer->expire >= time(NULL);

			receiving &= fresh && peer->sak_used;
			transmitting &= fresh && peer->sak_txed;
			if (peer->is_key_server &&
			    sci_equal(&peer->sci, &kay->key_server_sci))
				server_transmitting = fresh && peer->sak_txed;
		}
	}
	if (participant && participant->is_key_server && receiving)
		participant->to_dist_sak = false;
	ieee802_1x_cp_set_allreceiving(kay->cp, receiving);
	ieee802_1x_cp_set_all_transmitting(kay->cp, transmitting);
	ieee802_1x_cp_set_servertransmitting(kay->cp, server_transmitting);
}


static bool ieee802_1x_kay_sak_use_matches(
	const struct ieee802_1x_mka_ki *ki, u8 an,
	const u8 *mi, be32 kn, u8 peer_an)
{
	return ki->kn && ki->kn == be_to_host32(kn) && an == peer_an &&
		os_memcmp(ki->mi, mi, MI_LEN) == 0;
}


/**
 * ieee802_1x_mka_decode_sak_use_body -
 */
static int
ieee802_1x_mka_decode_sak_use_body(
	struct ieee802_1x_mka_participant *participant,
	const u8 *mka_msg, size_t msg_len)
{
	struct ieee802_1x_mka_hdr *hdr;
	struct ieee802_1x_mka_sak_use_body *body;
	struct ieee802_1x_kay_peer *peer;
	struct data_key *sa_key = NULL, *key;
	size_t body_len;
	const struct ieee802_1x_mka_ki *ki;
	u8 an;
	u64 lpn;
	struct ieee802_1x_kay *kay = participant->kay;
	u32 olpn, llpn;

	hdr = (struct ieee802_1x_mka_hdr *) mka_msg;
	body_len = get_mka_param_body_len(hdr);
	if ((body_len != 0) && (body_len < 40)) {
		wpa_printf(MSG_ERROR,
			   "KaY: MKA Use SAK Packet Body Length (%zu bytes) should be 0, 40, or more octets",
			   body_len);
		return -1;
	}

	/* Ignore a SAK Use from a peer we have not yet promoted to live (a
	 * transient during liveness establishment, wider under rekey/failover
	 * churn). If SAK Use decoding returns an error and the MKPDU has no
	 * Distributed SAK, decode_mkpdu() discards the MKPDU and resets our MI.
	 * Avoid treating this transient as an error, which can make both ends
	 * repeatedly reset their MIs instead of converging. */
	peer = ieee802_1x_kay_get_live_peer(participant,
					    participant->current_peer_id.mi);
	if (!peer) {
		wpa_printf(MSG_DEBUG,
			   "KaY: The peer (%s) is not yet my live peer - ignore MACsec SAK Use parameter set",
			   mi_txt(participant->current_peer_id.mi));
		return 0;
	}

	body = (struct ieee802_1x_mka_sak_use_body *) mka_msg;
	ieee802_1x_mka_dump_sak_use_body(body);

	/* TODO: what action should I take when peer does not support MACsec */
	if (body_len == 0) {
		wpa_printf(MSG_WARNING, "KaY: Peer does not support MACsec");
		return 0;
	}

	peer->sa_an_mask = 0;
	if (body->ltx || body->lrx)
		peer->sa_an_mask |= BIT(body->lan);
	if (body->otx || body->orx)
		peer->sa_an_mask |= BIT(body->oan);

	/* TODO: when the plain tx or rx of peer is true, should I change
	 * the attribute of controlled port
	 */
	if (body->prx)
		wpa_printf(MSG_WARNING, "KaY: peer's plain rx are TRUE");

	if (body->ptx)
		wpa_printf(MSG_WARNING, "KaY: peer's plain tx are TRUE");
	/* TODO: how to set the MACsec hardware when delay_protect is true */
	if (body->delay_protect &&
	    (!be_to_host32(body->llpn) || !be_to_host32(body->olpn))) {
		wpa_printf(MSG_WARNING,
			   "KaY: Lowest packet number should be greater than 0 when delay_protect is TRUE");
		return -1;
	}

	olpn = be_to_host32(body->olpn);
	llpn = be_to_host32(body->llpn);

	/* A standby actor can include SAK Use for liveness while leaving both
	 * the latest and old key state clear. */
	if (!body->lrx && !body->ltx && !body->orx && !body->otx)
		return 0;

	peer->old_sak_txed =
		(body->lrx && body->ltx && !body->otx &&
		 ieee802_1x_kay_sak_use_matches(&kay->oki, kay->oan,
			body->lsrv_mi, body->lkn, body->lan)) ||
		(body->orx && body->otx && !body->ltx &&
		 ieee802_1x_kay_sak_use_matches(&kay->oki, kay->oan,
			body->osrv_mi, body->okn, body->oan));

	/* A standby only supplies withdrawal evidence to its elected DistSAK
	 * path; it cannot advance the current principal's CP gates. */
	if (!ieee802_1x_kay_is_principal_participant(kay, participant))
		return 0;

	/* Compare against CP's installed key, not list insertion order or the
	 * peer's preferred slot. RETIRE advertises that same key as "old". */
	ki = kay->lki.kn ? &kay->lki : &kay->oki;
	an = kay->lki.kn ? kay->lan : kay->oan;
	dl_list_for_each(key, &kay->sak_list, struct data_key, list) {
		if (is_ki_equal(&key->key_identifier, ki)) {
			sa_key = key;
			break;
		}
	}
	if (!sa_key) {
		wpa_printf(MSG_INFO,
			   "KaY: We don't have a latest distributed key - ignore SAK use");
		return 0;
	}

	if (body->lrx && ieee802_1x_kay_sak_use_matches(
		    ki, an, body->lsrv_mi, body->lkn, body->lan)) {
		peer->sak_used = true;
		peer->sak_txed = body->ltx && !body->otx;
		lpn = llpn;
	} else if (body->orx && ieee802_1x_kay_sak_use_matches(
			   ki, an, body->osrv_mi, body->okn, body->oan)) {
		peer->sak_used = true;
		peer->sak_txed = body->otx && !body->ltx;
		lpn = olpn;
	} else {
		wpa_printf(MSG_INFO,
			   "KaY: Distributed keys don't match - ignore SAK use");
		return 0;
	}
	if (kay->mka_version == MKA_VERSION_1 && kay->pn_exhaustion == PENDING_XPN_EXHAUSTION) {
		/* If MKA Verseion is 1 and the cipher is XPN, the highest bits of PN need be recovered from dataplane*/
		struct receive_sc *rxsc;
		struct receive_sa *rxsa;
		bool found = false;
		u64 high_bits = 0, low_bits = 0;
		dl_list_for_each(rxsc, &participant->kay->rxsc_list,
				 struct receive_sc, list) {
			dl_list_for_each(rxsa, &rxsc->sa_list,
					 struct receive_sa, list) {
				if (sa_key && rxsa->pkey == sa_key) {
					secy_get_receive_lowest_pn(participant->kay, rxsa);
					high_bits = rxsa->lowest_pn & 0xFFFFFFFF00000000ULL;
					low_bits = rxsa->lowest_pn & 0x00000000FFFFFFFFULL;
					found = true;
					break;
				}
			}
			if (found)
				break;
		}
		if (found) {
			if (low_bits > lpn) {
				u64 highest_accept_bits = (low_bits + MAX_TOLERANT_PACKET_LOSS) & 0x00000000FFFFFFFFULL;
				if (low_bits < highest_accept_bits || highest_accept_bits < lpn) {
					lpn = rxsa->lowest_pn;
				} else {
					lpn = (high_bits + (1ULL << 32)) | (lpn & 0x00000000FFFFFFFFULL);
				}
			} else {
				lpn = high_bits | (lpn & 0x00000000FFFFFFFFULL);
			}
		}
	}
	sa_key->next_pn = lpn;

	/* If I'm key server, and detects peer member PN exhaustion, rekey.
	 * We only need to check the PN of the most recent distributed key. This
	 * could be the peer's "latest" or "old" key depending on its current
	 * state. If both "old" and "latest" keys are present then the "old" key
	 * has already been exhausted.
	 */
	if (participant->is_key_server && lpn > kay->pn_exhaustion) {
		participant->new_sak = true;
		wpa_printf(MSG_WARNING, "KaY: Peer LPN exhaustion");
	}

	/* Get the associated RX SAs of the keys for delay protection since both
	 * can be in use. Delay protect window (communicated via MKA) is tighter
	 * than SecY's current replay protect window, so tell SecY the new (and
	 * higher) lpn.
	 */
	if (body->delay_protect) {
		struct receive_sc *rxsc;
		struct receive_sa *rxsa;
		bool found = false;

		dl_list_for_each(rxsc, &participant->kay->rxsc_list,
				 struct receive_sc, list) {
			dl_list_for_each(rxsa, &rxsc->sa_list,
					 struct receive_sa, list) {
				if (sa_key && rxsa->pkey == sa_key) {
					found = true;
					break;
				}
			}
			if (found)
				break;
		}
		if (found) {
			secy_get_receive_lowest_pn(participant->kay, rxsa);
			if (lpn > rxsa->lowest_pn) {
				rxsa->lowest_pn = lpn;
				secy_set_receive_lowest_pn(participant->kay,
							   rxsa);
				wpa_printf(MSG_DEBUG,
					   "KaY: update dist LPN=%" PRIu64, lpn);
			}
		}

		/* FIX: Delay protection for the SA being replaced is not
		 * implemented. Note that this key will be active for at least
		 * MKA_SAK_RETIRE_TIME (3 seconds) but could be longer depending
		 * on how long it takes to get from RECEIVE to TRANSMITTING or
		 * if going via ABANDON. Delay protection does allow PNs within
		 * a 2 second window, so getting PN would be a lot of work for
		 * just 1 second's worth of protection.
		 */
	}

	return 0;
}


/**
 * ieee802_1x_mka_dist_sak_body_present
 */
static bool
ieee802_1x_mka_dist_sak_body_present(
	struct ieee802_1x_mka_participant *participant)
{
	return participant->is_key_server && participant->to_dist_sak &&
		participant->kay->new_key;
}


/**
 * ieee802_1x_kay_get_dist_sak_length
 */
static int
ieee802_1x_mka_get_dist_sak_length(
	struct ieee802_1x_mka_participant *participant)
{
	int length = MKA_HDR_LEN;
	unsigned int cs_index = participant->kay->macsec_csindex;

	if (participant->advised_desired && cs_index < CS_TABLE_SIZE) {
		length = sizeof(struct ieee802_1x_mka_dist_sak_body);
		if (cs_index != DEFAULT_CS_INDEX)
			length += CS_ID_LEN;

		length += cipher_suite_tbl[cs_index].sak_len + 8;
	}

	return MKA_ALIGN_LENGTH(length);
}


/**
 * ieee802_1x_mka_encode_dist_sak_body -
 */
static int
ieee802_1x_mka_encode_dist_sak_body(
	struct ieee802_1x_mka_participant *participant,
	struct wpabuf *buf)
{
	struct ieee802_1x_mka_dist_sak_body *body;
	struct data_key *sak;
	unsigned int length;
	unsigned int cs_index;
	int sak_pos;

	length = ieee802_1x_mka_get_dist_sak_length(participant);
	body = wpabuf_put(buf, length);
	body->type = MKA_DISTRIBUTED_SAK;
	set_mka_param_body_len(body, length - MKA_HDR_LEN);
	if (length == MKA_HDR_LEN) {
		body->confid_offset = 0;
		body->dan = 0;
		return 0;
	}

	sak = participant->kay->new_key;
	if (!sak) {
		wpa_printf(MSG_DEBUG,
			   "KaY: No SAK available to build Distributed SAK parameter set");
		return -1;
	}
	body->confid_offset = sak->confidentiality_offset;
	body->dan = sak->an;
	body->kn = host_to_be32(sak->key_identifier.kn);
	cs_index = participant->kay->macsec_csindex;
	sak_pos = 0;
	if (cs_index >= CS_TABLE_SIZE)
		return -1;
	if (cs_index != DEFAULT_CS_INDEX) {
		be64 cs;

		cs = host_to_be64(cipher_suite_tbl[cs_index].id);
		os_memcpy(body->sak, &cs, CS_ID_LEN);
		sak_pos = CS_ID_LEN;
	}
	if (aes_wrap(participant->kek.key, participant->kek.len,
		     cipher_suite_tbl[cs_index].sak_len / 8,
		     sak->key, body->sak + sak_pos)) {
		wpa_printf(MSG_ERROR, "KaY: AES wrap failed");
		return -1;
	}

	ieee802_1x_mka_dump_dist_sak_body(body);

	return 0;
}


/**
 * ieee802_1x_kay_init_data_key -
 */
static void ieee802_1x_kay_init_data_key(struct data_key *pkey)
{
	pkey->transmits = true;
	pkey->receives = true;
	os_get_time(&pkey->created_time);

	pkey->next_pn = 1;
	pkey->user = 1;
}


/* Defined later in this file; needed by the DIST_SAK "follow the key server"
 * path to hand controlled-port ownership to the CA the key server is keying. */
static int
ieee802_1x_kay_elect_key_server(struct ieee802_1x_mka_participant *participant,
			      bool principal_change);
static bool
ieee802_1x_kay_peer_is_elected_key_server(
	struct ieee802_1x_mka_participant *participant,
	struct ieee802_1x_kay_peer *cand);


static bool ieee802_1x_kay_all_peers_on_old_sak(
	struct ieee802_1x_mka_participant *participant, bool old_only)
{
	struct ieee802_1x_kay_peer *peer;
	time_t now = time(NULL);

	if (dl_list_empty(&participant->live_peers))
		return false;

	dl_list_for_each(peer, &participant->live_peers,
			 struct ieee802_1x_kay_peer, list) {
		if (!peer->old_sak_txed || peer->expire < now ||
		    (old_only && peer->sa_an_mask != BIT(participant->kay->oan)))
			return false;
	}

	return true;
}


/**
 * ieee802_1x_kay_decode_dist_sak_body -
 */
static int
ieee802_1x_mka_decode_dist_sak_body(
	struct ieee802_1x_mka_participant *participant,
	const u8 *mka_msg, size_t msg_len)
{
	struct ieee802_1x_mka_hdr *hdr;
	struct ieee802_1x_mka_dist_sak_body *body;
	struct ieee802_1x_kay_peer *peer;
	struct macsec_ciphersuite *cs;
	size_t body_len;
	struct data_key *sa_key = NULL;
	int sak_len;
	unsigned int csindex;
	u8 *wrap_sak;
	u8 *unwrap_sak;
	struct ieee802_1x_kay *kay = participant->kay;

	hdr = (struct ieee802_1x_mka_hdr *) mka_msg;
	body_len = get_mka_param_body_len(hdr);
	if ((body_len != 0) && (body_len != 28) && (body_len < 36)) {
		wpa_printf(MSG_ERROR,
			   "KaY: MKA Use SAK Packet Body Length (%zu bytes) should be 0, 28, 36, or more octets",
			   body_len);
		return -1;
	}

	if (participant->is_key_server) {
		wpa_printf(MSG_ERROR,
			   "KaY: Reject distributed SAK since I'm a key server");
		return -1;
	}
	if (!kay->macsec_desired ||
	    kay->macsec_capable == MACSEC_CAP_NOT_IMPLEMENTED) {
		wpa_printf(MSG_ERROR,
			   "KaY: I am not MACsec-desired or without MACsec capable");
		return -1;
	}

	peer = ieee802_1x_kay_get_live_peer(participant,
					    participant->current_peer_id.mi);
	if (!peer) {
		wpa_printf(MSG_ERROR,
			   "KaY: The key server is not in my live peers list");
		return -1;
	}
	if (!peer->is_key_server) {
		wpa_printf(MSG_ERROR,
			   "KaY: Reject distributed SAK from a peer that is not the key server");
		return -1;
	}

	/* Reject a DIST_SAK before touching shared principal/SecY state. The
	 * test is per-CA and side-effect free, so it is correct even before
	 * this CA is principal, and when a peer advertises different key-server
	 * priorities per CKN - Key Server Priority is per-participant, not
	 * port-scoped (802.1X-2010 Cl 9.5). */
	if (!ieee802_1x_kay_peer_is_elected_key_server(participant, peer)) {
		wpa_printf(MSG_ERROR, "KaY: The key server is not elected");
		return -1;
	}

	if (body_len == 0) {
		struct ieee802_1x_mka_participant *principal =
			ieee802_1x_kay_get_principal_participant(kay);

		participant->advised_desired = false;
		participant->to_use_sak = false;
		/* Only the CP owner (or nobody, at cold start) may downgrade
		 * the shared data path, so a standby CA's "no MACsec" advisory
		 * can't tear down another CA's live session. */
		if (!principal || principal == participant) {
			kay->authenticated = true;
			kay->secured = false;
			kay->failed = false;
			ieee802_1x_cp_connect_authenticated(kay->cp);
			ieee802_1x_cp_sm_step(kay->cp);
		}
		wpa_printf(MSG_WARNING, "KaY: The Key server advise no MACsec");
		return 0;
	}

	body = (struct ieee802_1x_mka_dist_sak_body *)mka_msg;
	ieee802_1x_mka_dump_dist_sak_body(body);
	dl_list_for_each(sa_key, &kay->sak_list, struct data_key, list)
	{
		if (os_memcmp(sa_key->key_identifier.mi,
			      participant->current_peer_id.mi, MI_LEN) == 0 &&
		    sa_key->key_identifier.kn == be_to_host32(body->kn)) {
			wpa_printf(MSG_DEBUG,
				   "KaY: SAK has already been installed - do not set it again");
			return 0;
		}
	}

	/* Validate and unwrap the SAK into locals before committing any
	 * ownership or data-path change, so a malformed SAK cannot leave the
	 * shared CP or cipher-suite selection half-updated. */
	if (body_len == 28) {
		sak_len = DEFAULT_SA_KEY_LEN;
		wrap_sak = body->sak;
		csindex = DEFAULT_CS_INDEX;
		cs = &cipher_suite_tbl[csindex];
	} else {
		unsigned int idx;

		cs = ieee802_1x_kay_get_cipher_suite(participant, body->sak,
						     &idx);
		if (!cs) {
			wpa_printf(MSG_ERROR,
				   "KaY: I can't support the Cipher Suite advised by key server");
			return -1;
		}
		sak_len = cs->sak_len;
		wrap_sak = body->sak + CS_ID_LEN;
		csindex = idx;
	}

	unwrap_sak = os_zalloc(sak_len);
	if (!unwrap_sak) {
		wpa_printf(MSG_ERROR, "KaY-%s: Out of memory", __func__);
		return -1;
	}
	if (aes_unwrap(participant->kek.key, participant->kek.len,
		       sak_len >> 3, wrap_sak, unwrap_sak)) {
		wpa_printf(MSG_ERROR, "KaY: AES unwrap failed");
		os_free(unwrap_sak);
		return -1;
	}
	sa_key = os_zalloc(sizeof(*sa_key));
	if (!sa_key) {
		os_free(unwrap_sak);
		return -1;
	}

	/* Real cipher/authorization changes retain CP's normal teardown path. */
	ieee802_1x_cp_set_ciphersuite(kay->cp, cs->id);
	ieee802_1x_cp_set_offset(kay->cp, body->confid_offset);
	if (ieee802_1x_cp_sak_pending(kay->cp)) {
		/* Replacing uncommitted RX is safe only when every live peer's
		 * current authenticated message still selects our old SAK.
		 * Once local TX starts, finish that rollover instead. */
		if (ieee802_1x_kay_all_peers_on_old_sak(participant, false))
			ieee802_1x_cp_abandon_latest_sak(kay->cp);
		if (ieee802_1x_cp_sak_pending(kay->cp)) {
			wpa_printf(MSG_DEBUG,
				   "KaY: Defer overlapping SAK until installed rollover completes");
			os_free(sa_key);
			os_free(unwrap_sak);
			return 0;
		}
	}
	wpa_hexdump_key(MSG_DEBUG, "\tAES Key Unwrap of SAK.:",
			unwrap_sak, sak_len);

	/* SAK validated; everything below commits state and does not fail. */

	/* Follow the key server: it distributes only on the CA it chose to own
	 * the CP, so take ownership for this CA rather than deadlocking on a
	 * keyless primary. Assumes a single key server drives the port. */
	if (!ieee802_1x_kay_is_principal_participant(kay, participant)) {
		wpa_printf(MSG_INFO,
			   "KaY: Following key server onto CKN %s for controlled-port ownership",
			   ckn_txt(&participant->ckn));
		ieee802_1x_kay_set_principal_participant(kay, participant);
		ieee802_1x_kay_elect_key_server(participant, true);
	}

	kay->macsec_csindex = csindex;
	if (body_len == 28)
		kay->macsec_cs_id = cs->id;

	participant->advised_desired = true;
	kay->authenticated = false;
	kay->secured = true;
	kay->failed = false;
	ieee802_1x_cp_connect_secure(kay->cp);
	ieee802_1x_cp_sm_step(kay->cp);

	os_memcpy(sa_key->key_identifier.mi, participant->current_peer_id.mi,
		  MI_LEN);
	sa_key->key_identifier.kn = be_to_host32(body->kn);

	sa_key->key = unwrap_sak;
	sa_key->key_len = sak_len;

	sa_key->confidentiality_offset = body->confid_offset;
	sa_key->an = body->dan;
	if (cs->is_xpn) {
		os_memcpy(sa_key->salt, sa_key->key_identifier.mi, MI_LEN);
		sa_key->salt[0] ^= (sa_key->key_identifier.kn >> 8) & 0xff;
		sa_key->salt[1] ^= (sa_key->key_identifier.kn) & 0xff;
		sa_key->salt[2] ^= (sa_key->key_identifier.kn >> 24) & 0xff;
		sa_key->salt[3] ^= (sa_key->key_identifier.kn >> 16) & 0xff;
	}
	ieee802_1x_kay_init_data_key(sa_key);

	ieee802_1x_kay_use_data_key(sa_key);
	dl_list_add(&kay->sak_list, &sa_key->list);

	ieee802_1x_cp_set_distributedki(kay->cp, &sa_key->key_identifier);
	ieee802_1x_cp_set_distributedan(kay->cp, body->dan);
	ieee802_1x_cp_signal_newsak(kay->cp);
	ieee802_1x_cp_sm_step(kay->cp);

	kay->rcvd_keys++;
	participant->to_use_sak = true;

	return 0;
}


/**
 * ieee802_1x_mka_icv_body_present
 */
static bool
ieee802_1x_mka_icv_body_present(struct ieee802_1x_mka_participant *participant)
{
	return true;
}


/**
 * ieee802_1x_kay_get_icv_length
 */
static int
ieee802_1x_mka_get_icv_length(struct ieee802_1x_mka_participant *participant)
{
	int length;

	/* Determine if we need space for the ICV Indicator */
	if (mka_alg_tbl[participant->kay->mka_algindex].icv_len !=
	    DEFAULT_ICV_LEN)
		length = sizeof(struct ieee802_1x_mka_icv_body);
	else
		length = 0;
	length += mka_alg_tbl[participant->kay->mka_algindex].icv_len;

	return MKA_ALIGN_LENGTH(length);
}


/**
 * ieee802_1x_mka_encode_icv_body -
 */
static int
ieee802_1x_mka_encode_icv_body(struct ieee802_1x_mka_participant *participant,
			       struct wpabuf *buf)
{
	struct ieee802_1x_mka_icv_body *body;
	unsigned int length;
	u8 cmac[MAX_ICV_LEN];

	length = ieee802_1x_mka_get_icv_length(participant);
	if (mka_alg_tbl[participant->kay->mka_algindex].icv_len !=
	    DEFAULT_ICV_LEN)  {
		wpa_printf(MSG_DEBUG, "KaY: ICV Indicator");
		body = wpabuf_put(buf, MKA_HDR_LEN);
		body->type = MKA_ICV_INDICATOR;
		length -= MKA_HDR_LEN;
		set_mka_param_body_len(body, length);
	}

	if (mka_alg_tbl[participant->kay->mka_algindex].icv_hash(
		    participant->ick.key, participant->ick.len,
		    wpabuf_head(buf), wpabuf_len(buf), cmac)) {
		wpa_printf(MSG_ERROR, "KaY: failed to calculate ICV");
		return -1;
	}
	wpa_hexdump(MSG_DEBUG, "KaY: ICV", cmac, length);

	os_memcpy(wpabuf_put(buf, length), cmac, length);

	return 0;
}

/**
 * ieee802_1x_mka_decode_icv_body -
 */
static const u8 *
ieee802_1x_mka_decode_icv_body(struct ieee802_1x_mka_participant *participant,
			       const u8 *mka_msg, size_t msg_len)
{
	const struct ieee802_1x_mka_hdr *hdr;
	const struct ieee802_1x_mka_icv_body *body;
	size_t body_len;
	size_t left_len;
	u8 body_type;
	const u8 *pos;

	pos = mka_msg;
	left_len = msg_len;
	while (left_len > MKA_HDR_LEN + DEFAULT_ICV_LEN) {
		hdr = (const struct ieee802_1x_mka_hdr *) pos;
		body_len = MKA_ALIGN_LENGTH(get_mka_param_body_len(hdr));
		body_type = get_mka_param_body_type(hdr);

		if (left_len < body_len + MKA_HDR_LEN)
			break;

		if (body_type != MKA_ICV_INDICATOR) {
			left_len -= MKA_HDR_LEN + body_len;
			pos += MKA_HDR_LEN + body_len;
			continue;
		}

		body = (const struct ieee802_1x_mka_icv_body *) pos;
		if (body_len
		    < mka_alg_tbl[participant->kay->mka_algindex].icv_len)
			return NULL;

		return body->icv;
	}

	return mka_msg + msg_len - DEFAULT_ICV_LEN;
}


/**
 * ieee802_1x_mka_decode_dist_cak_body-
 */
static int
ieee802_1x_mka_decode_dist_cak_body(
	struct ieee802_1x_mka_participant *participant,
	const u8 *mka_msg, size_t msg_len)
{
	struct ieee802_1x_mka_hdr *hdr;
	size_t body_len;

	hdr = (struct ieee802_1x_mka_hdr *) mka_msg;
	body_len = get_mka_param_body_len(hdr);
	if (body_len < 28) {
		wpa_printf(MSG_ERROR,
			   "KaY: MKA Use CAK Packet Body Length (%zu bytes) should be 28 or more octets",
			   body_len);
		return -1;
	}

	return 0;
}


/**
 * ieee802_1x_mka_decode_kmd_body -
 */
static int
ieee802_1x_mka_decode_kmd_body(
	struct ieee802_1x_mka_participant *participant,
	const u8 *mka_msg, size_t msg_len)
{
	struct ieee802_1x_mka_hdr *hdr;
	size_t body_len;

	hdr = (struct ieee802_1x_mka_hdr *) mka_msg;
	body_len = get_mka_param_body_len(hdr);
	if (body_len < 5) {
		wpa_printf(MSG_ERROR,
			   "KaY: MKA Use KMD Packet Body Length (%zu bytes) should be 5 or more octets",
			   body_len);
		return -1;
	}

	return 0;
}


/**
 * ieee802_1x_mka_decode_announce_body -
 */
static int ieee802_1x_mka_decode_announce_body(
	struct ieee802_1x_mka_participant *participant,
	const u8 *mka_msg, size_t msg_len)
{
	return 0;
}


struct mka_param_body_handler {
	int (*body_tx)(struct ieee802_1x_mka_participant *participant,
		       struct wpabuf *buf);
	int (*body_rx)(struct ieee802_1x_mka_participant *participant,
		       const u8 *mka_msg, size_t msg_len);
	int (*body_length)(struct ieee802_1x_mka_participant *participant);
	bool (*body_present)(struct ieee802_1x_mka_participant *participant);
};


static struct mka_param_body_handler mka_body_handler[] = {
	/* Basic parameter set */
	{
		.body_tx      = ieee802_1x_mka_encode_basic_body,
		.body_rx      = NULL,
		.body_length  = ieee802_1x_mka_basic_body_length,
		.body_present = ieee802_1x_mka_basic_body_present
	},

	/* Live Peer List parameter set */
	{
		.body_tx      = ieee802_1x_mka_encode_live_peer_body,
		.body_rx      = ieee802_1x_mka_decode_live_peer_body,
		.body_length  = ieee802_1x_mka_get_live_peer_length,
		.body_present = ieee802_1x_mka_live_peer_body_present
	},

	/* Potential Peer List parameter set */
	{
		.body_tx      = ieee802_1x_mka_encode_potential_peer_body,
		.body_rx      = ieee802_1x_mka_decode_potential_peer_body,
		.body_length  = ieee802_1x_mka_get_potential_peer_length,
		.body_present = ieee802_1x_mka_potential_peer_body_present
	},

	/* MACsec SAK Use parameter set */
	{
		.body_tx      = ieee802_1x_mka_encode_sak_use_body,
		.body_rx      = ieee802_1x_mka_decode_sak_use_body,
		.body_length  = ieee802_1x_mka_get_sak_use_length,
		.body_present = ieee802_1x_mka_sak_use_body_present
	},

	/* Distributed SAK parameter set */
	{
		.body_tx      = ieee802_1x_mka_encode_dist_sak_body,
		.body_rx      = ieee802_1x_mka_decode_dist_sak_body,
		.body_length  = ieee802_1x_mka_get_dist_sak_length,
		.body_present = ieee802_1x_mka_dist_sak_body_present
	},

	/* Distribute CAK parameter set */
	{
		.body_tx      = NULL,
		.body_rx      = ieee802_1x_mka_decode_dist_cak_body,
		.body_length  = NULL,
		.body_present = NULL
	},

	/* KMD parameter set */
	{
		.body_tx      = NULL,
		.body_rx      = ieee802_1x_mka_decode_kmd_body,
		.body_length  = NULL,
		.body_present = NULL
	},

	/* Announcement parameter set */
	{
		.body_tx      = NULL,
		.body_rx      = ieee802_1x_mka_decode_announce_body,
		.body_length  = NULL,
		.body_present = NULL
	},

	/* ICV Indicator parameter set */
	{
		.body_tx      = ieee802_1x_mka_encode_icv_body,
		.body_rx      = NULL,
		.body_length  = ieee802_1x_mka_get_icv_length,
		.body_present = ieee802_1x_mka_icv_body_present
	},
};


/**
 * ieee802_1x_kay_use_data_key - Take reference on a key
 */
static void ieee802_1x_kay_use_data_key(struct data_key *pkey)
{
	pkey->user++;
}


/**
 * ieee802_1x_kay_deinit_data_key - Release reference on a key and
 * free if there are no remaining users
 */
static void ieee802_1x_kay_deinit_data_key(struct data_key *pkey)
{
	if (!pkey)
		return;

	pkey->user--;
	if (pkey->user > 1)
		return;

	os_free(pkey->key);
	os_free(pkey);
}


static bool ieee802_1x_kay_ki_is_set(const struct ieee802_1x_mka_ki *ki)
{
	/* KNs start at 1 and the CP zeroes the KI when it releases the SA. */
	return ki->kn != 0;
}


/* IEEE Std 802.1AE-2018, 9.6: the AN is two bits, so at most four SAs per SC. */
#define MAX_AN 4

static unsigned int ieee802_1x_kay_an_count(const struct ieee802_1x_kay *kay)
{
	if (kay->max_sa_per_sc < 1 || kay->max_sa_per_sc > MAX_AN)
		return MAX_AN;
	return kay->max_sa_per_sc;
}


/**
 * ieee802_1x_kay_select_dist_an - Pick the AN for the next SAK
 *
 * IEEE Std 802.1X-2020, 9.9: the Key Server assigns ANs in sequence, starting
 * from the first AN after the last SAK in use. A free-running counter gets the
 * sequence right but not the starting point, so a rekey that follows an
 * abandoned distribution or a principal handover can land on an AN that still
 * holds an SA. The SecY then deletes it (IEEE Std 802.1AE-2018, 10.7.13 and
 * 10.7.22).
 *
 * ANs holding one of our own SAs are skipped. An AN only a peer reports is a
 * key we have already released, so it is taken only when nothing else is free;
 * excluding it outright would let a peer that never converges block rekeying.
 */
static u8 ieee802_1x_kay_select_dist_an(
	struct ieee802_1x_mka_participant *participant)
{
	struct ieee802_1x_kay *kay = participant->kay;
	struct ieee802_1x_kay_peer *peer;
	unsigned int max = ieee802_1x_kay_an_count(kay);
	/* A reduced-SA device forces itself key server (see kay_init), so our
	 * own ANs are always within max. */
	u8 next = kay->dist_an;
	u8 mine = 0, theirs = 0;
	int fallback = -1;
	unsigned int i;

	/* Start after the most recently installed SAK, or continue the
	 * sequence if none is installed. The scan below folds next. */
	if (ieee802_1x_kay_ki_is_set(&kay->oki)) {
		mine |= BIT(kay->oan);
		next = kay->oan + 1;
	}
	if (ieee802_1x_kay_ki_is_set(&kay->lki)) {
		mine |= BIT(kay->lan);
		next = kay->lan + 1;
	}

	dl_list_for_each(peer, &participant->live_peers,
			 struct ieee802_1x_kay_peer, list)
		theirs |= peer->sa_an_mask;

	for (i = 0; i < max; i++) {
		u8 an = (next + i) % max;

		if (mine & BIT(an))
			continue;
		if (!(theirs & BIT(an)))
			return an;
		if (fallback < 0)
			fallback = an;
	}

	if (fallback >= 0)
		return fallback;

	/* No AN is free, so both SAKs are installed. The CP releases one before
	 * installing the new SAK: it abandons the latest until we transmit on
	 * it, and retires the old after. Take the one it will free. */
	return kay->ltx ? kay->oan : kay->lan;
}


/**
 * ieee802_1x_kay_generate_new_sak -
 */
static int
ieee802_1x_kay_generate_new_sak(struct ieee802_1x_mka_participant *participant)
{
	struct data_key *sa_key = NULL;
	struct ieee802_1x_kay_peer *peer;
	struct ieee802_1x_kay *kay = participant->kay;
	bool lifetime_elapsed =
		time(NULL) - kay->dist_time >= MKA_LIFE_TIME / 1000;
	int ctx_len, ctx_offset;
	u8 *context;
	unsigned int key_len;
	u8 *key;
	struct macsec_ciphersuite *cs;
	u8 an;

	if (ieee802_1x_cp_sak_pending(kay->cp)) {
		/* If a peer still reports the candidate, let it finish rather
		 * than starting a replacement on our own initiative. */
		if (lifetime_elapsed && kay->new_key &&
		    kay->new_key->carried_across_ca &&
		    is_ki_equal(&kay->lki, &kay->new_key->key_identifier) &&
		    ieee802_1x_kay_is_principal_participant(kay, participant) &&
		    ieee802_1x_kay_all_peers_on_old_sak(participant, true))
			ieee802_1x_cp_abandon_latest_sak(kay->cp);
		if (ieee802_1x_cp_sak_pending(kay->cp)) {
			wpa_printf(MSG_DEBUG,
				   "KaY: Defer fresh SAK until installed rollover completes");
			return -1;
		}
	}

	/* check condition for generating a fresh SAK:
	 * must have one live peer
	 * and MKA life time elapse since last distribution
	 * or potential peer is empty
	 */
	if (dl_list_empty(&participant->live_peers)) {
		wpa_printf(MSG_ERROR,
			   "KaY: Live peers list must not be empty when generating fresh SAK");
		return -1;
	}

	/* FIXME: A fresh SAK not generated until
	 * the live peer list contains at least one peer and
	 * MKA life time has elapsed since the prior SAK was first distributed,
	 * or the Key server's potential peer is empty
	 * but I can't understand the second item, so
	 * here only check first item and ingore
	 *   && (!dl_list_empty(&participant->potential_peers))) {
	 */
	if (!lifetime_elapsed) {
		wpa_printf(MSG_ERROR,
			   "KaY: Life time has not elapsed since prior SAK distributed");
		return -1;
	}

	cs = &cipher_suite_tbl[kay->macsec_csindex];
	key_len = cs->sak_len;

	an = ieee802_1x_kay_select_dist_an(participant);

	key = os_zalloc(key_len);
	if (!key) {
		wpa_printf(MSG_ERROR, "KaY-%s: Out of memory", __func__);
		return -1;
	}

	ctx_len = key_len + sizeof(kay->dist_kn);
	dl_list_for_each(peer, &participant->live_peers,
			 struct ieee802_1x_kay_peer, list)
		ctx_len += sizeof(peer->mi);
	ctx_len += sizeof(participant->mi);

	context = os_zalloc(ctx_len);
	if (!context)
		goto fail;

	ctx_offset = 0;
	if (os_get_random(context + ctx_offset, key_len) < 0)
		goto fail;

	ctx_offset += key_len;
	dl_list_for_each(peer, &participant->live_peers,
			 struct ieee802_1x_kay_peer, list) {
		os_memcpy(context + ctx_offset, peer->mi, sizeof(peer->mi));
		ctx_offset += sizeof(peer->mi);
	}
	os_memcpy(context + ctx_offset, participant->mi,
		  sizeof(participant->mi));
	ctx_offset += sizeof(participant->mi);
	os_memcpy(context + ctx_offset, &kay->dist_kn, sizeof(kay->dist_kn));

	if (key_len == 16 || key_len == 32) {
		if (ieee802_1x_sak_aes_cmac(participant->cak.key,
					    participant->cak.len,
					    context, ctx_len,
					    key, key_len)) {
			wpa_printf(MSG_ERROR, "KaY: Failed to generate SAK");
			goto fail;
		}
	} else {
		wpa_printf(MSG_ERROR, "KaY: SAK Length(%u) not supported",
			   key_len);
		goto fail;
	}
	wpa_hexdump_key(MSG_DEBUG, "KaY: generated new SAK", key, key_len);
	os_free(context);
	context = NULL;

	sa_key = os_zalloc(sizeof(*sa_key));
	if (!sa_key) {
		wpa_printf(MSG_ERROR, "KaY-%s: Out of memory", __func__);
		goto fail;
	}

	sa_key->key = key;
	sa_key->key_len = key_len;
	os_memcpy(sa_key->key_identifier.mi, participant->mi, MI_LEN);
	sa_key->key_identifier.kn = kay->dist_kn;

	sa_key->confidentiality_offset = kay->macsec_confidentiality;
	sa_key->an = an;
	if (cs->is_xpn) {
		os_memcpy(sa_key->salt, &sa_key->key_identifier.mi, MI_LEN);
		sa_key->salt[0] ^= (sa_key->key_identifier.kn >> 8) & 0xff;
		sa_key->salt[1] ^= (sa_key->key_identifier.kn) & 0xff;
		sa_key->salt[2] ^= (sa_key->key_identifier.kn >> 24) & 0xff;
		sa_key->salt[3] ^= (sa_key->key_identifier.kn >> 16) & 0xff;
	}
	ieee802_1x_kay_init_data_key(sa_key);

	kay->new_key = sa_key;

	ieee802_1x_kay_use_data_key(sa_key);
	dl_list_add(&kay->sak_list, &sa_key->list);

	ieee802_1x_cp_set_ciphersuite(kay->cp, cs->id);
	ieee802_1x_cp_sm_step(kay->cp);
	ieee802_1x_cp_set_offset(kay->cp, kay->macsec_confidentiality);
	ieee802_1x_cp_sm_step(kay->cp);
	ieee802_1x_cp_set_distributedki(kay->cp, &sa_key->key_identifier);
	ieee802_1x_cp_set_distributedan(kay->cp, sa_key->an);
	ieee802_1x_cp_signal_newsak(kay->cp);
	ieee802_1x_cp_sm_step(kay->cp);

	dl_list_for_each(peer, &participant->live_peers,
			 struct ieee802_1x_kay_peer, list) {
		peer->sak_used = false;
		peer->sak_txed = false;
	}

	kay->dist_kn++;
	kay->dist_an = (an + 1) % ieee802_1x_kay_an_count(kay);

	kay->dist_time = time(NULL);

	return 0;

fail:
	os_free(key);
	os_free(context);
	return -1;
}


static int compare_priorities(const struct ieee802_1x_kay_peer *peer,
			      const struct ieee802_1x_kay_peer *other)
{
	if (peer->key_server_priority < other->key_server_priority)
		return -1;
	if (other->key_server_priority < peer->key_server_priority)
		return 1;

	return os_memcmp(peer->sci.addr, other->sci.addr, ETH_ALEN);
}


/**
 * ieee802_1x_kay_actor_as_peer - Build the actor's identity in peer form
 */
static void ieee802_1x_kay_actor_as_peer(struct ieee802_1x_kay *kay,
					 struct ieee802_1x_kay_peer *peer)
{
	os_memset(peer, 0, sizeof(*peer));
	peer->key_server_priority = kay->actor_priority;
	os_memcpy(&peer->sci, &kay->actor_sci, sizeof(peer->sci));
}


/**
 * ieee802_1x_kay_peer_is_elected_key_server - side-effect-free key-server test
 *
 * Returns true iff @cand is the key server this participant would elect for its
 * CA: the highest-priority (lowest key_server_priority, then lowest SCI)
 * key-server-capable live peer, with the local actor neither outranking nor
 * tying it. Reads only this CA's own live peers, so it is correct on a standby
 * CA too.
 */
static bool
ieee802_1x_kay_peer_is_elected_key_server(
	struct ieee802_1x_mka_participant *participant,
	struct ieee802_1x_kay_peer *cand)
{
	struct ieee802_1x_kay *kay = participant->kay;
	struct ieee802_1x_kay_peer *peer, *key_server = NULL;

	if (!cand || !cand->is_key_server)
		return false;

	dl_list_for_each(peer, &participant->live_peers,
			 struct ieee802_1x_kay_peer, list) {
		if (!peer->is_key_server)
			continue;
		if (!key_server || compare_priorities(peer, key_server) < 0)
			key_server = peer;
	}

	if (key_server != cand)
		return false;

	/* If the actor is key-server-capable and outranks (or ties) the peer,
	 * the actor is (or would share) the key-server role, so the peer is not
	 * the sole elected key server and its DIST_SAK must not be followed. */
	if (participant->can_be_key_server) {
		struct ieee802_1x_kay_peer tmp;

		ieee802_1x_kay_actor_as_peer(kay, &tmp);
		if (compare_priorities(&tmp, key_server) <= 0)
			return false;
	}

	return true;
}


/**
 * ieee802_1x_kay_elect_key_server - elect the key server
 * when to elect: whenever the live peers list changes
 */
static int
ieee802_1x_kay_elect_key_server(struct ieee802_1x_mka_participant *participant,
			      bool principal_change)
{
	struct ieee802_1x_kay_peer *peer;
	struct ieee802_1x_kay_peer *key_server = NULL;
	struct ieee802_1x_kay *kay = participant->kay;
	bool i_is_key_server;
	int priority_comparison;

	if (participant->is_obliged_key_server) {
		participant->new_sak = true;
		participant->to_dist_sak = false;
		if (ieee802_1x_kay_is_principal_participant(kay, participant))
			ieee802_1x_cp_set_electedself(kay->cp, true);
		return 0;
	}

	/* elect the key server among the peers */
	dl_list_for_each(peer, &participant->live_peers,
			 struct ieee802_1x_kay_peer, list) {
		if (!peer->is_key_server)
			continue;

		if (!key_server) {
			key_server = peer;
			continue;
		}

		if (compare_priorities(peer, key_server) < 0)
			key_server = peer;
	}

	/* elect the key server between me and the above elected peer */
	i_is_key_server = false;
	if (key_server && participant->can_be_key_server) {
		struct ieee802_1x_kay_peer tmp;

		ieee802_1x_kay_actor_as_peer(kay, &tmp);
		priority_comparison = compare_priorities(&tmp, key_server);
		if (priority_comparison < 0) {
			i_is_key_server = true;
		} else if (priority_comparison == 0) {
			wpa_printf(MSG_WARNING,
				   "KaY: Cannot elect key server between me and peer, duplicate MAC detected");
			key_server = NULL;
		}
	} else if (participant->can_be_key_server) {
		i_is_key_server = true;
	}

	if (i_is_key_server) {
		participant->is_key_server = true;
		participant->to_dist_sak = false;
		participant->is_elected = true;
	} else if (key_server) {
		participant->is_key_server = false;
		participant->is_elected = true;
	} else {
		participant->is_key_server = false;
		participant->is_elected = false;
	}

	/* Election above only sets this participant's key-server role within
	 * its own CA. CP ownership is chosen by reconcile_principal(); a
	 * standby must not drive the shared CP or distribute SAKs. */
	if (!ieee802_1x_kay_is_principal_participant(kay, participant))
		return 0;

	if (i_is_key_server) {
		ieee802_1x_cp_set_electedself(kay->cp, true);
		if (!sci_equal(&kay->key_server_sci, &kay->actor_sci)) {
			ieee802_1x_cp_signal_chgdserver(kay->cp);
			ieee802_1x_cp_sm_step(kay->cp);
		}

		/* Defer a handover with a retained SAK, preserving any pending
		 * settle window. Ordinary peer elections need no new window. */
		if (participant->to_use_sak &&
		    (principal_change ||
		     eloop_is_timeout_registered(ieee802_1x_kay_deferred_rekey,
						 kay, NULL)))
			ieee802_1x_kay_arm_deferred_rekey(kay);
		else
			participant->new_sak = true;
		wpa_printf(MSG_DEBUG, "KaY: I am elected as key server");

		os_memcpy(&kay->key_server_sci, &kay->actor_sci,
			  sizeof(kay->key_server_sci));
		kay->key_server_priority = kay->actor_priority;
	} else if (key_server) {
		wpa_printf(MSG_DEBUG,
			   "KaY: Peer %s was elected as the key server",
			   mi_txt(key_server->mi));
		ieee802_1x_cp_set_electedself(kay->cp, false);
		if (!sci_equal(&kay->key_server_sci, &key_server->sci)) {
			ieee802_1x_cp_signal_chgdserver(kay->cp);
			ieee802_1x_cp_sm_step(kay->cp);
		}

		os_memcpy(&kay->key_server_sci, &key_server->sci,
			  sizeof(kay->key_server_sci));
		kay->key_server_priority = key_server->key_server_priority;
	}

	return 0;
}


/**
 * ieee802_1x_kay_decide_macsec_use - the key server determinate
 *		 how to use MACsec: whether use MACsec and its capability
 * protectFrames will be advised if the key server and one of its live peers are
 * MACsec capable and one of those request MACsec protection
 */
static int
ieee802_1x_kay_decide_macsec_use(
	struct ieee802_1x_mka_participant *participant)
{
	struct ieee802_1x_kay *kay = participant->kay;
	struct ieee802_1x_kay_peer *peer;
	enum macsec_cap less_capability;
	bool has_peer;

	/* Only the principal drives the shared CP and global secured/
	 * authenticated state. A standby may elect itself key server of its own
	 * CA for viability, but must not touch the CP or datapath key state. */
	if (!ieee802_1x_kay_is_principal_participant(kay, participant))
		return 0;

	if (!participant->is_key_server)
		return -1;

	/* key server self is MACsec-desired and requesting MACsec */
	if (!kay->macsec_desired) {
		participant->advised_desired = false;
		return -1;
	}
	if (kay->macsec_capable == MACSEC_CAP_NOT_IMPLEMENTED) {
		participant->advised_desired = false;
		return -1;
	}
	less_capability = kay->macsec_capable;

	/* at least one of peers is MACsec-desired and requesting MACsec */
	has_peer = false;
	dl_list_for_each(peer, &participant->live_peers,
			 struct ieee802_1x_kay_peer, list) {
		if (!peer->macsec_desired)
			continue;

		if (peer->macsec_capability == MACSEC_CAP_NOT_IMPLEMENTED)
			continue;

		less_capability = (less_capability < peer->macsec_capability) ?
			less_capability : peer->macsec_capability;
		has_peer = true;
	}

	if (has_peer) {
		participant->advised_desired = true;
		participant->advised_capability = less_capability;
		kay->authenticated = false;
		kay->secured = true;
		kay->failed = false;
		ieee802_1x_cp_connect_secure(kay->cp);
		ieee802_1x_cp_sm_step(kay->cp);
	} else {
		participant->advised_desired = false;
		participant->advised_capability = MACSEC_CAP_NOT_IMPLEMENTED;
		participant->to_use_sak = false;
		kay->authenticated = true;
		kay->secured = false;
		kay->failed = false;
		os_memset(&kay->lki, 0, sizeof(kay->lki));
		kay->lan = 0;
		kay->ltx = false;
		kay->lrx = false;
		os_memset(&kay->oki, 0, sizeof(kay->oki));
		kay->oan = 0;
		kay->otx = false;
		kay->orx = false;
		ieee802_1x_cp_connect_authenticated(kay->cp);
		ieee802_1x_cp_sm_step(kay->cp);
	}

	return 0;
}

static const u8 pae_group_addr[ETH_ALEN] = {
	0x01, 0x80, 0xc2, 0x00, 0x00, 0x03
};


/**
 * ieee802_1x_kay_encode_mkpdu -
 */
static int
ieee802_1x_kay_encode_mkpdu(struct ieee802_1x_mka_participant *participant,
			    struct wpabuf *pbuf)
{
	unsigned int i;
	struct ieee8023_hdr *ether_hdr;
	struct ieee802_1x_hdr *eapol_hdr;

	ether_hdr = wpabuf_put(pbuf, sizeof(*ether_hdr));
	os_memcpy(ether_hdr->dest, pae_group_addr, sizeof(ether_hdr->dest));
	os_memcpy(ether_hdr->src, participant->kay->actor_sci.addr,
		  sizeof(ether_hdr->dest));
	ether_hdr->ethertype = host_to_be16(ETH_P_EAPOL);
	wpa_printf(MSG_DEBUG, "KaY: Ethernet header: DA=" MACSTR " SA=" MACSTR
		   " Ethertype=0x%x",
		   MAC2STR(ether_hdr->dest), MAC2STR(ether_hdr->src),
		   be_to_host16(ether_hdr->ethertype));

	eapol_hdr = wpabuf_put(pbuf, sizeof(*eapol_hdr));
	eapol_hdr->version = EAPOL_VERSION;
	eapol_hdr->type = IEEE802_1X_TYPE_EAPOL_MKA;
	eapol_hdr->length = host_to_be16(wpabuf_tailroom(pbuf));
	wpa_printf(MSG_DEBUG,
		   "KaY: Common EAPOL PDU structure: Protocol Version=%u Packet Type=%u Packet Body Length=%u",
		   eapol_hdr->version, eapol_hdr->type,
		   be_to_host16(eapol_hdr->length));

	for (i = 0; i < ARRAY_SIZE(mka_body_handler); i++) {
		if (mka_body_handler[i].body_present &&
		    mka_body_handler[i].body_present(participant)) {
			if (mka_body_handler[i].body_tx(participant, pbuf))
				return -1;
		}
	}

	return 0;
}


/**
 * ieee802_1x_participant_send_mkpdu -
 */
static int
ieee802_1x_participant_send_mkpdu(
	struct ieee802_1x_mka_participant *participant)
{
	struct wpabuf *buf;
	struct ieee802_1x_kay *kay = participant->kay;
	size_t length = 0;
	unsigned int i;

	wpa_printf(MSG_DEBUG, "KaY: Encode and send an MKPDU (ifname=%s)",
		   kay->if_name);
	length += sizeof(struct ieee802_1x_hdr) + sizeof(struct ieee8023_hdr);
	for (i = 0; i < ARRAY_SIZE(mka_body_handler); i++) {
		if (mka_body_handler[i].body_present &&
		    mka_body_handler[i].body_present(participant))
			length += mka_body_handler[i].body_length(participant);
	}

	buf = wpabuf_alloc(length);
	if (!buf) {
		wpa_printf(MSG_ERROR, "KaY: out of memory");
		return -1;
	}

	if (ieee802_1x_kay_encode_mkpdu(participant, buf)) {
		wpa_printf(MSG_ERROR, "KaY: encode mkpdu fail");
		return -1;
	}

	wpa_hexdump_buf(MSG_MSGDUMP, "KaY: Outgoing MKPDU", buf);
	l2_packet_send(kay->l2_mka, NULL, 0, wpabuf_head(buf), wpabuf_len(buf));
	wpabuf_free(buf);

	kay->active = true;
	participant->active = true;

	return 0;
}


static void ieee802_1x_kay_deinit_transmit_sa(struct transmit_sa *psa);

static void ieee802_1x_delete_transmit_sa(struct ieee802_1x_kay *kay,
					  struct transmit_sa *sa)
{
	secy_disable_transmit_sa(kay, sa);
	secy_delete_transmit_sa(kay, sa);
	ieee802_1x_kay_deinit_transmit_sa(sa);
}


/**
 * ieee802_1x_kay_select_principal - Choose which CA should own the CP
 *
 * First match wins:
 *   0. Keep a viable fallback in charge of its own unfinished rekey.
 *   1. We are key server on a CA with live peers - that CA, primary preferred.
 *   2. We are not key server - the CA we are receiving SAKs on, i.e. the
 *      incumbent, while it still has live peers.
 *   3. Otherwise - any active CA with live peers, primary preferred.
 *   4. Otherwise - whatever is currently set, while it is still active.
 *
 * Rules 3 and 4 are the floor that keeps the port owned. create_sas() and all
 * SecY bookkeeping are gated on having an owner, so a port that surrenders the
 * pointer programs nothing while MKA keeps running and the link stays up - it
 * fails silently. Rule 3 must not be narrowed to key servers, rule 4 is
 * upstream's PSK behaviour rather than a safety net, and neither may be gated
 * on kay->secured: that is only set once an owner exists.
 *
 * Bring-up deliberately diverges from upstream - nobody owns the port until a
 * live peer proves which CA can carry it. Every reader of the pointer either
 * tolerates NULL or needs a SAK, which cannot exist before a live peer.
 *
 * Returns the CA that should own the CP, or NULL when none can.
 */
static struct ieee802_1x_mka_participant *
ieee802_1x_kay_select_principal(struct ieee802_1x_kay *kay)
{
	struct ieee802_1x_mka_participant *p, *cur, *live = NULL;
	struct ieee802_1x_mka_participant *key_server = NULL;

	cur = ieee802_1x_kay_get_principal_participant(kay);

	/* CAs other than the primary are best effort and rank equally, so the
	 * choice among them is unspecified. */
	dl_list_for_each(p, &kay->participant_list,
			 struct ieee802_1x_mka_participant, list) {
		if (!p->active || dl_list_empty(&p->live_peers))
			continue;
		if (p->is_elected && p->is_key_server &&
		    (!key_server || p->is_primary))
			key_server = p;
		if (!live || p->is_primary)
			live = p;
	}

	if (key_server && key_server->is_primary && cur && !cur->is_primary &&
	    cur->active && cur->is_elected && cur->is_key_server &&
	    kay->new_key && !kay->new_key->carried_across_ca &&
	    os_memcmp(kay->new_key->key_identifier.mi, cur->mi, MI_LEN) == 0 &&
	    ieee802_1x_cp_sak_pending(kay->cp)) {
		struct ieee802_1x_kay_peer *peer;
		time_t now = time(NULL);

		dl_list_for_each(peer, &cur->live_peers,
				 struct ieee802_1x_kay_peer, list) {
			if (peer->expire >= now)
				return cur;
		}
	}

	if (key_server)
		return key_server;			/* 1 */
	if (cur && cur->active && !dl_list_empty(&cur->live_peers))
		return cur;				/* 2 */
	if (live)
		return live;				/* 3 */
	if (cur && cur->active)
		return cur;				/* 4 */

	return NULL;
}


/**
 * ieee802_1x_kay_deferred_rekey - Fire the post-promotion key-material rekey
 *
 * A promotion keeps running the migrated SAK, so deferring the fresh SAK by a
 * few hello times lets both ends settle before it runs as an ordinary
 * make-before-break rekey under the new principal's CKN.
 */
static void ieee802_1x_kay_deferred_rekey(void *eloop_ctx, void *timeout_ctx)
{
	struct ieee802_1x_kay *kay = eloop_ctx;
	struct ieee802_1x_mka_participant *principal;

	principal = ieee802_1x_kay_get_principal_participant(kay);
	if (!principal)
		return;

	/* Only a key server with a live peer may rekey. Otherwise the peer owns
	 * rekeying, or the next live-peer/ownership transition runs election
	 * again and schedules a new request. */
	if (!principal->is_key_server || dl_list_empty(&principal->live_peers))
		return;

	/* Ownership moved again before this fired, so restart the window; the
	 * migrated SAK keeps the data path up meanwhile. */
	if (kay->principal_changed) {
		ieee802_1x_kay_arm_deferred_rekey(kay);
		return;
	}

	wpa_printf(MSG_DEBUG,
		   "KaY: deferred post-promotion rekey under principal CKN");
	principal->new_sak = true;
}


/**
 * ieee802_1x_kay_arm_deferred_rekey - Arm the coalesced post-promotion rekey
 *
 * Non-resetting on purpose: an already-pending deferral keeps its fire time, so
 * a burst of swaps and the peer churn that follows collapse into one rekey
 * ~3x hello after the first arm. Only a change of principal restarts the
 * window, since each new owner needs its own settle time.
 */
static void ieee802_1x_kay_arm_deferred_rekey(struct ieee802_1x_kay *kay)
{
	if (eloop_is_timeout_registered(ieee802_1x_kay_deferred_rekey, kay,
					NULL))
		return;
	kay->principal_changed = false;
	eloop_register_timeout((3 * kay->mka_hello_time) / 1000, 0,
			       ieee802_1x_kay_deferred_rekey, kay, NULL);
}


/**
 * ieee802_1x_kay_reconcile_principal - Act on the principal decision
 *
 * Recomputes the CP owner via select_principal(), assigns it, then drives the
 * shared CP/SecY to match. All datapath side effects of an ownership change
 * are confined here. Called whenever the live-peer topology changes.
 */
static void
ieee802_1x_kay_reconcile_principal(struct ieee802_1x_kay *kay)
{
	struct ieee802_1x_mka_participant *want, *prev;
	struct data_key *sak, *tmp;

	prev = ieee802_1x_kay_get_principal_participant(kay);
	want = ieee802_1x_kay_select_principal(kay);
	ieee802_1x_kay_set_principal_participant(kay, want);

	/* Only keep MACsec up if the owner has a live peer; otherwise fall
	 * through and tear the SAK down. */
	if (want && !dl_list_empty(&want->live_peers)) {
		/* Re-elect only when ownership actually moved; doing it every
		 * pass would re-arm the deferred rekey each tick. */
		if (want != prev)
			ieee802_1x_kay_elect_key_server(want, true);
		ieee802_1x_kay_decide_macsec_use(want);
		return;
	}

	if (!prev)
		return;

	/* No usable MKA remains; drop any deferred rekey and tear the data path
	 * down. */
	eloop_cancel_timeout(ieee802_1x_kay_deferred_rekey, kay, NULL);
	wpa_printf(MSG_INFO,
		   "KaY: No CA has a live peer; tearing down the controlled port");
	kay->authenticated = false;
	kay->secured = false;
	kay->failed = false;
	dl_list_for_each_safe(sak, tmp, &kay->sak_list, struct data_key, list)
		ieee802_1x_kay_delete_sas(kay, &sak->key_identifier);
	os_memset(&kay->lki, 0, sizeof(kay->lki));
	kay->lan = 0;
	kay->ltx = false;
	kay->lrx = false;
	os_memset(&kay->oki, 0, sizeof(kay->oki));
	kay->oan = 0;
	kay->otx = false;
	kay->orx = false;
	ieee802_1x_cp_connect_pending(kay->cp);
	ieee802_1x_cp_sm_step(kay->cp);
}


/**
 * ieee802_1x_kay_peer_sci_live_on_sibling - is this SCI still a live peer of
 * another participant (CA) on the same port?
 *
 * Distinguishes an orchestrated fallback swap (the same physical peer carried
 * make-before-break by a sibling CA) from a genuine key-server loss. SCI is
 * derived from the peer's MAC+port, so a match means the very same station is
 * still live under another CKN on this port.
 */
static bool
ieee802_1x_kay_peer_sci_live_on_sibling(struct ieee802_1x_kay *kay,
					struct ieee802_1x_mka_participant *self,
					const struct ieee802_1x_mka_sci *sci)
{
	struct ieee802_1x_mka_participant *p;
	struct ieee802_1x_kay_peer *peer;

	dl_list_for_each(p, &kay->participant_list,
			 struct ieee802_1x_mka_participant, list) {
		if (p == self)
			continue;
		dl_list_for_each(peer, &p->live_peers,
				 struct ieee802_1x_kay_peer, list) {
			if (sci_equal(&peer->sci, sci))
				return true;
		}
	}

	return false;
}


static bool ieee802_1x_kay_draining_rekey(
	struct ieee802_1x_mka_participant *participant, time_t now)
{
	struct ieee802_1x_kay *kay = participant->kay;
	struct ieee802_1x_kay_peer *peer;

	if (!participant->active ||
	    !ieee802_1x_kay_is_principal_participant(kay, participant) ||
	    !kay->oki.kn || !ieee802_1x_cp_sak_pending(kay->cp))
		return false;

	dl_list_for_each(peer, &participant->live_peers,
			 struct ieee802_1x_kay_peer, list) {
		if (peer->expire >= now)
			return true;
	}
	return false;
}


/**
 * ieee802_1x_participant_timer -
 */
static void ieee802_1x_participant_timer(void *eloop_ctx, void *timeout_ctx)
{
	struct ieee802_1x_mka_participant *participant;
	struct ieee802_1x_kay *kay;
	struct ieee802_1x_kay_peer *peer, *pre_peer;
	time_t now = time(NULL);
	bool lp_changed;
	struct ieee802_1x_mka_sci ks_removed_sci;
	bool ks_removed_sci_valid = false;

	participant = (struct ieee802_1x_mka_participant *)eloop_ctx;
	kay = participant->kay;
	wpa_printf(MSG_DEBUG, "KaY: Participant timer (ifname=%s)",
		   kay->if_name);
	if (participant->cak_life) {
		if (now > participant->cak_life)
			goto delete_mka;
	}

	/* should delete MKA instance if there are not live peers
	 * when the MKA life elapsed since its creating */
	if (participant->mka_life) {
		if (dl_list_empty(&participant->live_peers)) {
			if (now > participant->mka_life)
				goto delete_mka;
		} else {
			participant->mka_life = 0;
		}
	}

	lp_changed = false;
	dl_list_for_each_safe(peer, pre_peer, &participant->live_peers,
			      struct ieee802_1x_kay_peer, list) {
		if (now > peer->expire) {
			wpa_printf(MSG_DEBUG, "KaY: Live peer removed");
			wpa_hexdump(MSG_DEBUG, "\tMI: ", peer->mi,
				    sizeof(peer->mi));
			wpa_printf(MSG_DEBUG, "\tMN: %d", peer->mn);
			ieee802_1x_kay_deref_receive_sc(kay, &peer->sci);
			if (peer->is_key_server) {
				os_memcpy(&ks_removed_sci, &peer->sci,
					  sizeof(ks_removed_sci));
				ks_removed_sci_valid = true;
			}
			dl_list_del(&peer->list);
			os_free(peer);
			lp_changed = true;
		}
	}

	/**
	 * Key server may be removed due to the ingress packets delay.
	 * In this situation, the endpoint of key server may not be aware of
	 * this participant who has removed the key server from the peer list.
	 * Because the egress traffic is normal, the key server will not
	 * remove this participant from the peer list of key server.
	 * So in the next MKA message, the key server will not dispatch a
	 * new SAK to this participant.
	 * And this participant can not be aware that is a new round
	 * of communication so it will not update its mi at re-adding
	 * the key server to its peer list.
	 * So we need to update mi to avoid the failure of the re-establishment
	 * MKA session.
	 */
	if (ks_removed_sci_valid) {
		/*
		 * The MI reset above only exists to coax the key server into
		 * re-dispatching a SAK, which a fallback-CAK swap does not need
		 * (a sibling CA already carries the port). Resetting would
		 * leave the key server holding our old and new MI as two live
		 * peers for one SCI, starving its all_receiving gate.
		 */
		if (ieee802_1x_kay_peer_sci_live_on_sibling(kay, participant,
							    &ks_removed_sci)) {
			wpa_printf(MSG_DEBUG,
				   "KaY: Key server peer expired but same SCI is live on a sibling CA - re-establishing under same MI (no reset)");
		} else if (!reset_participant_mi(participant)) {
			wpa_printf(MSG_WARNING, "KaY: Could not update mi");
		} else {
			wpa_printf(MSG_DEBUG, "KaY: Update mi");
		}
	}

	if (lp_changed) {
		if (!dl_list_empty(&participant->live_peers))
			ieee802_1x_kay_elect_key_server(participant, false);

		/* Reconcile before quiescing a now-peerless CA: the handover
		 * carries to_use_sak onto the new principal, so clearing
		 * it first would drop the SAK-Use body for the still-installed
		 * SAK and open a datapath gap until the next rekey. */
		ieee802_1x_kay_reconcile_principal(kay);

		if (dl_list_empty(&participant->live_peers)) {
			/* Now inert: stop advertising so a peerless CA does not
			 * offer a retired SAK. Any continuity was already
			 * carried to the new principal. */
			participant->advised_desired = false;
			participant->advised_capability =
				MACSEC_CAP_NOT_IMPLEMENTED;
			participant->to_use_sak = false;
			participant->is_key_server = false;
			participant->is_elected = false;
		}
	}

	if (participant->delete_pending) {
		struct os_reltime now_rel;

		if (!ieee802_1x_kay_draining_rekey(participant, now)) {
			ieee802_1x_kay_delete_mka(kay, &participant->ckn);
			return;
		}
		if (os_get_reltime(&now_rel) < 0 ||
		    os_reltime_expired(&now_rel, &participant->delete_requested,
				       MKA_DELETE_WAIT_SECONDS)) {
			wpa_printf(MSG_WARNING,
				   "KaY: %s: Removing deleted MKA after SAK didnt settle",
				   kay->if_name);
			ieee802_1x_kay_delete_mka(kay, &participant->ckn);
			return;
		}
	}

	dl_list_for_each_safe(peer, pre_peer, &participant->potential_peers,
			      struct ieee802_1x_kay_peer, list) {
		if (now > peer->expire) {
			wpa_printf(MSG_DEBUG, "KaY: Potential peer removed");
			wpa_hexdump(MSG_DEBUG, "\tMI: ", peer->mi,
				    sizeof(peer->mi));
			wpa_printf(MSG_DEBUG, "\tMN: %d", peer->mn);
			dl_list_del(&peer->list);
			os_free(peer);
		}
	}

	/* A deferred primary return need not produce another live-peer edge. */
	if (!lp_changed && !participant->is_primary &&
	    ieee802_1x_kay_is_principal_participant(kay, participant)) {
		struct ieee802_1x_mka_participant *want =
			ieee802_1x_kay_select_principal(kay);

		if (want && want->is_primary)
			ieee802_1x_kay_reconcile_principal(kay);
	}

	/* Ownership is otherwise only recomputed on live-peer edges, and a peer
	 * that simply keeps talking never generates one. A no-op unless the
	 * port is unowned. */
	if (!ieee802_1x_kay_get_principal_participant(kay) &&
	    !dl_list_empty(&participant->live_peers)) {
		wpa_printf(MSG_INFO,
			   "KaY: Controlled port has no owner while CKN %s has a live peer; reselecting",
			   ckn_txt(&participant->ckn));
		ieee802_1x_kay_reconcile_principal(kay);
	}

	/* The deferred rekey is a one-shot that drops itself if the principal
	 * or its live peers changed while it was pending, and only an ownership
	 * move re-arms it. Key off the SecY, not to_use_sak: a dropped rekey
	 * leaves the bookkeeping claiming a SAK the port does not have. */
	if (kay->macsec_desired && participant->is_key_server &&
	    ieee802_1x_kay_is_principal_participant(kay, participant) &&
	    !dl_list_empty(&participant->live_peers) &&
	    !participant->new_sak && !participant->to_dist_sak &&
	    kay->txsc && dl_list_empty(&kay->txsc->sa_list))
		ieee802_1x_kay_arm_deferred_rekey(kay);

	/* Only the principal distributes SAKs, so drop any rekey a demoted CA
	 * was holding. An unowned port is not a demotion, so it must not clear
	 * a pending rekey here. */
	if (!participant->is_key_server ||
	    (ieee802_1x_kay_get_principal_participant(kay) &&
	     !ieee802_1x_kay_is_principal_participant(kay, participant))) {
		participant->new_sak = false;
		participant->to_dist_sak = false;
	} else if (!participant->delete_pending && participant->new_sak &&
		   !ieee802_1x_kay_generate_new_sak(participant)) {
		/* Cleared only once a SAK is actually generated:
		 * generate_new_sak() fails transiently while the shared
		 * dist_time holdoff has not elapsed, and clearing it
		 * unconditionally would drop the pending rekey entirely. */
		participant->to_dist_sak = true;
		participant->new_sak = false;
		/* This rekey satisfies any pending deferred post-promotion
		 * rekey, so drop it rather than rotating twice. */
		eloop_cancel_timeout(ieee802_1x_kay_deferred_rekey, kay, NULL);
	}

	if (participant->retry_count < MAX_RETRY_CNT ||
	    participant->mode == PSK) {
		ieee802_1x_participant_send_mkpdu(participant);
		participant->retry_count++;
	}

	eloop_register_timeout(kay->mka_hello_time / 1000, 0,
			       ieee802_1x_participant_timer,
			       participant, NULL);

	return;

delete_mka:
	kay->authenticated = false;
	kay->secured = false;
	kay->failed = true;
	ieee802_1x_kay_delete_mka(kay, &participant->ckn);
}


/**
 * ieee802_1x_kay_init_transmit_sa -
 */
static struct transmit_sa *
ieee802_1x_kay_init_transmit_sa(struct transmit_sc *psc, u8 an, u32 next_PN,
				struct data_key *key)
{
	struct transmit_sa *psa;

	key->tx_latest = true;
	key->rx_latest = true;

	psa = os_zalloc(sizeof(*psa));
	if (!psa) {
		wpa_printf(MSG_ERROR, "%s: out of memory", __func__);
		return NULL;
	}

	if (key->confidentiality_offset >= CONFIDENTIALITY_OFFSET_0 &&
	    key->confidentiality_offset <= CONFIDENTIALITY_OFFSET_50)
		psa->confidentiality = true;
	else
		psa->confidentiality = false;

	psa->an = an;
	ieee802_1x_kay_use_data_key(key);
	psa->pkey = key;
	psa->next_pn = next_PN;
	psa->advertised_lpn = next_PN > 1 ? next_PN - 1 : 1;
	psa->sc = psc;

	os_get_time(&psa->created_time);
	psa->in_use = false;

	dl_list_add(&psc->sa_list, &psa->list);
	wpa_printf(MSG_DEBUG,
		   "KaY: Create transmit SA(an: %hhu, next_pn: %u) of SC",
		   an, next_PN);

	return psa;
}


/**
 * ieee802_1x_kay_deinit_transmit_sa -
 */
static void ieee802_1x_kay_deinit_transmit_sa(struct transmit_sa *psa)
{
	ieee802_1x_kay_deinit_data_key(psa->pkey);
	psa->pkey = NULL;
	wpa_printf(MSG_DEBUG,
		   "KaY: Delete transmit SA(an: %hhu) of SC",
		   psa->an);
	dl_list_del(&psa->list);
	os_free(psa);
}


/**
 * init_transmit_sc -
 */
static struct transmit_sc *
ieee802_1x_kay_init_transmit_sc(const struct ieee802_1x_mka_sci *sci)
{
	struct transmit_sc *psc;

	psc = os_zalloc(sizeof(*psc));
	if (!psc) {
		wpa_printf(MSG_ERROR, "%s: out of memory", __func__);
		return NULL;
	}
	os_memcpy(&psc->sci, sci, sizeof(psc->sci));

	os_get_time(&psc->created_time);
	psc->transmitting = false;
	psc->encoding_sa = false;
	psc->enciphering_sa = false;

	dl_list_init(&psc->sa_list);
	wpa_printf(MSG_DEBUG, "KaY: Create transmit SC - SCI: %s",
		   sci_txt(&psc->sci));

	return psc;
}


/**
 * ieee802_1x_kay_deinit_transmit_sc -
 */
static void
ieee802_1x_kay_deinit_transmit_sc(
	struct ieee802_1x_kay *kay, struct transmit_sc *psc)
{
	struct transmit_sa *psa, *tmp;

	wpa_printf(MSG_DEBUG, "KaY: Delete transmit SC");
	dl_list_for_each_safe(psa, tmp, &psc->sa_list, struct transmit_sa, list)
		ieee802_1x_delete_transmit_sa(kay, psa);

	secy_delete_transmit_sc(kay, psc);
	os_free(psc);
}


/****************** Interface between CP and KAY *********************/
/**
 * ieee802_1x_kay_set_latest_sa_attr -
 */
int ieee802_1x_kay_set_latest_sa_attr(struct ieee802_1x_kay *kay,
				      struct ieee802_1x_mka_ki *lki, u8 lan,
				      bool ltx, bool lrx)
{
	/* Guard: only record SecY key state while a CA owns the controlled
	 * port. The state lives on the KaY (one shared SecY), so the principal
	 * is only a "CP is active" check here. */
	if (!ieee802_1x_kay_get_principal_participant(kay))
		return -1;

	if (!lki)
		os_memset(&kay->lki, 0, sizeof(kay->lki));
	else
		os_memcpy(&kay->lki, lki, sizeof(kay->lki));

	kay->lan = lan;
	kay->ltx = ltx;
	kay->lrx = lrx;

	return 0;
}


/**
 * ieee802_1x_kay_set_old_sa_attr -
 */
int ieee802_1x_kay_set_old_sa_attr(struct ieee802_1x_kay *kay,
				   struct ieee802_1x_mka_ki *oki,
				   u8 oan, bool otx, bool orx)
{
	/* See ieee802_1x_kay_set_latest_sa_attr(): the state lives on the KaY;
	 * the principal is only a "CP is active" guard. */
	if (!ieee802_1x_kay_get_principal_participant(kay))
		return -1;

	if (!oki || !is_ki_equal(oki, &kay->oki) || oan != kay->oan) {
		struct ieee802_1x_mka_participant *p;
		struct ieee802_1x_kay_peer *peer;

		dl_list_for_each(p, &kay->participant_list,
				 struct ieee802_1x_mka_participant, list)
			dl_list_for_each(peer, &p->live_peers,
					 struct ieee802_1x_kay_peer, list)
				peer->old_sak_txed = false;
	}

	if (!oki)
		os_memset(&kay->oki, 0, sizeof(kay->oki));
	else
		os_memcpy(&kay->oki, oki, sizeof(kay->oki));

	kay->oan = oan;
	kay->otx = otx;
	kay->orx = orx;

	return 0;
}


static struct transmit_sa * lookup_txsa_by_an(struct transmit_sc *txsc, u8 an)
{
	struct transmit_sa *txsa;

	dl_list_for_each(txsa, &txsc->sa_list, struct transmit_sa, list) {
		if (txsa->an == an)
			return txsa;
	}

	return NULL;
}


static struct receive_sa * lookup_rxsa_by_an(struct receive_sc *rxsc, u8 an)
{
	struct receive_sa *rxsa;

	dl_list_for_each(rxsa, &rxsc->sa_list, struct receive_sa, list) {
		if (rxsa->an == an)
			return rxsa;
	}

	return NULL;
}


/**
 * ieee802_1x_kay_create_sas -
 */
int ieee802_1x_kay_create_sas(struct ieee802_1x_kay *kay,
			      struct ieee802_1x_mka_ki *lki)
{
	struct data_key *sa_key, *latest_sak;
	struct ieee802_1x_mka_participant *principal;
	struct receive_sc *rxsc;
	struct receive_sa *rxsa;
	struct transmit_sa *txsa;
	struct macsec_ciphersuite *cs;

	principal = ieee802_1x_kay_get_principal_participant(kay);
	if (!principal)
		return -1;

	latest_sak = NULL;
	dl_list_for_each(sa_key, &kay->sak_list, struct data_key, list) {
		if (is_ki_equal(&sa_key->key_identifier, lki)) {
			sa_key->rx_latest = true;
			sa_key->tx_latest = true;
			latest_sak = sa_key;
			principal->to_use_sak = true;
		} else {
			sa_key->rx_latest = false;
			sa_key->tx_latest = false;
		}
	}
	if (!latest_sak) {
		wpa_printf(MSG_ERROR, "KaY: lki related sak not found");
		return -1;
	}
	{
		struct ieee802_1x_kay_peer *peer;

		dl_list_for_each(peer, &principal->live_peers,
				 struct ieee802_1x_kay_peer, list) {
			peer->sak_used = peer->sak_txed = false;
			peer->old_sak_txed = false;
		}
	}

	cs = &cipher_suite_tbl[kay->macsec_csindex];
	if (cs->is_xpn) {
		/* Calculate SSCIs */
		u32 ssci = dl_list_len(&kay->rxsc_list) + 1;
		dl_list_for_each(rxsc, &kay->rxsc_list, struct receive_sc,
				 list) {
			if (os_memcmp(&rxsc->sci, &kay->txsc->sci,
				      sizeof(struct ieee802_1x_mka_sci)) > 0) {
				kay->txsc->ssci = ssci--;
			}
			rxsc->ssci = ssci--;
		}
		if (ssci) {
			kay->txsc->ssci = ssci--;
		}
	}

	dl_list_for_each(rxsc, &kay->rxsc_list, struct receive_sc, list) {
		while ((rxsa = lookup_rxsa_by_an(rxsc, latest_sak->an)) != NULL)
			ieee802_1x_delete_receive_sa(kay, rxsa);

		rxsa = ieee802_1x_kay_init_receive_sa(rxsc, latest_sak->an, 1,
						      latest_sak);
		if (!rxsa)
			return -1;

		secy_create_receive_sa(kay, rxsa);
	}

	while ((txsa = lookup_txsa_by_an(kay->txsc, latest_sak->an)) !=
	       NULL)
		ieee802_1x_delete_transmit_sa(kay, txsa);

	txsa = ieee802_1x_kay_init_transmit_sa(kay->txsc, latest_sak->an,
					       latest_sak->next_pn ?
					       latest_sak->next_pn : 1,
					       latest_sak);
	if (!txsa)
		return -1;

	secy_create_transmit_sa(kay, txsa);



	return 0;
}


/**
 * ieee802_1x_kay_delete_sas -
 */
int ieee802_1x_kay_delete_sas(struct ieee802_1x_kay *kay,
			      struct ieee802_1x_mka_ki *ki)
{
	struct data_key *sa_key, *pre_key;
	struct transmit_sa *txsa, *pre_txsa;
	struct receive_sa *rxsa, *pre_rxsa;
	struct receive_sc *rxsc;

	wpa_printf(MSG_DEBUG, "KaY: Entry into %s", __func__);
	/* CP can finish teardown after the last CA has removed the TX SC. */
	if (kay->txsc) {
		dl_list_for_each_safe(txsa, pre_txsa, &kay->txsc->sa_list,
				      struct transmit_sa, list) {
			if (is_ki_equal(&txsa->pkey->key_identifier, ki))
				ieee802_1x_delete_transmit_sa(kay, txsa);
		}
	}

	/* remove the receive sa */
	dl_list_for_each(rxsc, &kay->rxsc_list, struct receive_sc, list) {
		dl_list_for_each_safe(rxsa, pre_rxsa, &rxsc->sa_list,
				      struct receive_sa, list) {
			if (is_ki_equal(&rxsa->pkey->key_identifier, ki))
				ieee802_1x_delete_receive_sa(kay, rxsa);
		}
	}

	/* remove the sak */
	dl_list_for_each_safe(sa_key, pre_key, &kay->sak_list,
			      struct data_key, list) {
		if (is_ki_equal(&sa_key->key_identifier, ki)) {
			if (kay->new_key == sa_key)
				kay->new_key = NULL;
			dl_list_del(&sa_key->list);
			ieee802_1x_kay_deinit_data_key(sa_key);
			break;
		}
	}

	return 0;
}


bool ieee802_1x_kay_tx_sak_in_use(struct ieee802_1x_kay *kay,
				const struct ieee802_1x_mka_ki *ki)
{
	struct transmit_sa *sa;

	if (!kay->txsc || !ki)
		return false;
	dl_list_for_each(sa, &kay->txsc->sa_list, struct transmit_sa, list) {
		if (is_ki_equal(&sa->pkey->key_identifier, ki))
			return sa->in_use;
	}
	return false;
}


/**
 * ieee802_1x_kay_enable_tx_sas -
 */
int ieee802_1x_kay_enable_tx_sas(struct ieee802_1x_kay *kay,
				 struct ieee802_1x_mka_ki *lki)
{
	struct ieee802_1x_mka_participant *principal;
	struct transmit_sa *txsa;

	principal = ieee802_1x_kay_get_principal_participant(kay);
	if (!principal)
		return -1;

	dl_list_for_each(txsa, &kay->txsc->sa_list, struct transmit_sa,
			 list) {
		if (is_ki_equal(&txsa->pkey->key_identifier, lki)) {
			txsa->in_use = true;
			secy_enable_transmit_sa(kay, txsa);
			ieee802_1x_cp_set_usingtransmitas(
				principal->kay->cp, true);
			ieee802_1x_cp_sm_step(principal->kay->cp);
		}
	}

	return 0;
}


/**
 * ieee802_1x_kay_enable_rx_sas -
 */
int ieee802_1x_kay_enable_rx_sas(struct ieee802_1x_kay *kay,
				 struct ieee802_1x_mka_ki *lki)
{
	struct ieee802_1x_mka_participant *principal;
	struct receive_sa *rxsa;
	struct receive_sc *rxsc;

	principal = ieee802_1x_kay_get_principal_participant(kay);
	if (!principal)
		return -1;

	dl_list_for_each(rxsc, &kay->rxsc_list, struct receive_sc, list) {
		dl_list_for_each(rxsa, &rxsc->sa_list, struct receive_sa, list)
		{
			if (is_ki_equal(&rxsa->pkey->key_identifier, lki)) {
				rxsa->in_use = true;
				secy_enable_receive_sa(kay, rxsa);
				ieee802_1x_cp_set_usingreceivesas(
					principal->kay->cp, true);
				ieee802_1x_cp_sm_step(principal->kay->cp);
			}
		}
	}

	return 0;
}


/**
 * ieee802_1x_kay_enable_new_info -
 */
int ieee802_1x_kay_enable_new_info(struct ieee802_1x_kay *kay)
{
	struct ieee802_1x_mka_participant *principal;

	principal = ieee802_1x_kay_get_principal_participant(kay);
	if (!principal)
		return -1;

	if (principal->retry_count < MAX_RETRY_CNT || principal->mode == PSK) {
		ieee802_1x_participant_send_mkpdu(principal);
		principal->retry_count++;
	}

	return 0;
}


/**
 * ieee802_1x_kay_mkpdu_sanity_check -
 * Sanity checks specified in IEEE Std 802.1X-2010, 11.11.2 (Validation of
 * MKPDUs)
 */
static int ieee802_1x_kay_mkpdu_sanity_check(struct ieee802_1x_kay *kay,
					     const u8 *buf, size_t len)
{
	struct ieee8023_hdr *eth_hdr;
	struct ieee802_1x_hdr *eapol_hdr;
	struct ieee802_1x_mka_hdr *mka_hdr;
	struct ieee802_1x_mka_basic_body *body;
	size_t mka_msg_len;
	struct ieee802_1x_mka_participant *participant;
	size_t body_len;
	size_t ckn_len;
	u8 icv[MAX_ICV_LEN];
	const u8 *msg_icv;

	/* len > eth+eapol header already verified in kay_l2_receive();
	 * likewise, eapol_hdr->length validated there */
	eth_hdr = (struct ieee8023_hdr *) buf;
	eapol_hdr = (struct ieee802_1x_hdr *) (eth_hdr + 1);
	mka_hdr = (struct ieee802_1x_mka_hdr *) (eapol_hdr + 1);

	wpa_printf(MSG_DEBUG, "KaY: Ethernet header: DA=" MACSTR " SA=" MACSTR
		   " Ethertype=0x%x",
		   MAC2STR(eth_hdr->dest), MAC2STR(eth_hdr->src),
		   be_to_host16(eth_hdr->ethertype));

	/* the destination address shall not be an individual address */
	if (os_memcmp(eth_hdr->dest, pae_group_addr, ETH_ALEN) != 0) {
		wpa_printf(MSG_DEBUG,
			   "KaY: ethernet destination address is not PAE group address");
		return -1;
	}

	wpa_printf(MSG_DEBUG,
		   "KaY: Common EAPOL PDU structure: Protocol Version=%u Packet Type=%u Packet Body Length=%u",
		   eapol_hdr->version, eapol_hdr->type,
		   be_to_host16(eapol_hdr->length));

	/* MKPDU shall not be less than 32 octets */
	mka_msg_len = be_to_host16(eapol_hdr->length);
	if (mka_msg_len < 32) {
		wpa_printf(MSG_DEBUG, "KaY: MKPDU is less than 32 octets");
		return -1;
	}
	/* MKPDU shall be a multiple of 4 octets */
	if ((mka_msg_len % 4) != 0) {
		wpa_printf(MSG_DEBUG,
			   "KaY: MKPDU is not multiple of 4 octets");
		return -1;
	}

	wpa_hexdump(MSG_MSGDUMP, "KaY: EAPOL-MKA Packet Body (MKPDU)",
		    mka_hdr, mka_msg_len);

	/* Room for body_len already verified in kay_l2_receive() */
	body = (struct ieee802_1x_mka_basic_body *) mka_hdr;
	body_len = get_mka_param_body_len(body);
	/* EAPOL-MKA body should comprise basic parameter set and ICV */
	if (mka_msg_len < MKA_HDR_LEN + body_len + DEFAULT_ICV_LEN) {
		wpa_printf(MSG_ERROR,
			   "KaY: Received EAPOL-MKA Packet Body Length (%zu bytes) is less than the Basic Parameter Set Header Length (%zu bytes) + the Basic Parameter Set Body Length (%zu bytes) + %d bytes of ICV",
			   mka_msg_len, MKA_HDR_LEN,
			   body_len, DEFAULT_ICV_LEN);
		return -1;
	}

	if (body_len < sizeof(struct ieee802_1x_mka_basic_body) - MKA_HDR_LEN) {
		wpa_printf(MSG_DEBUG, "KaY: Too small body length %zu",
			   body_len);
		return -1;
	}
	ckn_len = body_len -
		(sizeof(struct ieee802_1x_mka_basic_body) - MKA_HDR_LEN);
	if (ckn_len < 1 || ckn_len > MAX_CKN_LEN) {
		wpa_printf(MSG_WARNING,
			   "KaY: Received EAPOL-MKA CKN Length (%zu bytes) is out of range (<= %u bytes)",
			   ckn_len, MAX_CKN_LEN);
		return -1;
	}

	ieee802_1x_mka_dump_basic_body(body);

	/* CKN should be owned by I */
	participant = ieee802_1x_kay_get_participant(kay, body->ckn, ckn_len);
	if (!participant) {
		wpa_printf(MSG_DEBUG, "KaY: CKN is not included in my CA");
		return -1;
	}

	/* algorithm agility check */
	if (os_memcmp(body->algo_agility, mka_algo_agility,
		      sizeof(body->algo_agility)) != 0) {
		wpa_printf(MSG_INFO,
			   "KaY: Peer's algorithm agility (%s) not supported",
			   algo_agility_txt(body->algo_agility));
		return -1;
	}

	/* ICV check */
	/*
	 * The ICV will comprise the final octets of the packet body, whatever
	 * its size, not the fixed length 16 octets, indicated by the EAPOL
	 * packet body length.
	 */
	if (len < mka_alg_tbl[kay->mka_algindex].icv_len ||
	    mka_alg_tbl[kay->mka_algindex].icv_hash(
		    participant->ick.key, participant->ick.len,
		    buf, len - mka_alg_tbl[kay->mka_algindex].icv_len, icv)) {
		wpa_printf(MSG_ERROR, "KaY: Failed to calculate ICV");
		return -1;
	}

	msg_icv = ieee802_1x_mka_decode_icv_body(participant,
						 (const u8 *) mka_hdr,
						 mka_msg_len);
	if (!msg_icv) {
		wpa_printf(MSG_WARNING, "KaY: No ICV in MKPDU - ignore it");
		return -1;
	}
	wpa_hexdump(MSG_DEBUG, "KaY: Received ICV",
		    msg_icv, mka_alg_tbl[kay->mka_algindex].icv_len);
	if (os_memcmp_const(msg_icv, icv,
			    mka_alg_tbl[kay->mka_algindex].icv_len) != 0) {
		wpa_printf(MSG_WARNING,
			   "KaY: Computed ICV is not equal to Received ICV");
		wpa_hexdump(MSG_DEBUG, "KaY: Calculated ICV",
			    icv, mka_alg_tbl[kay->mka_algindex].icv_len);
		return -1;
	}

	return 0;
}


/**
 * ieee802_1x_kay_decode_mkpdu -
 */
static int ieee802_1x_kay_decode_mkpdu(struct ieee802_1x_kay *kay,
				       const u8 *buf, size_t len)
{
	struct ieee802_1x_mka_participant *participant;
	struct ieee802_1x_mka_hdr *hdr;
	struct ieee802_1x_kay_peer *peer;
	struct ieee802_1x_kay_peer *pre_peer;
	size_t body_len;
	size_t left_len;
	u8 body_type;
	int i;
	const u8 *pos;
	bool handled[256];
	bool bad_sak_use = false; /* Error detected while processing SAK Use
				   * parameter set */
	bool i_in_peerlist, is_in_live_peer, is_in_potential_peer;

	wpa_printf(MSG_DEBUG, "KaY: Decode received MKPDU (ifname=%s)",
		   kay->if_name);
	if (ieee802_1x_kay_mkpdu_sanity_check(kay, buf, len))
		return -1;

	/* handle basic parameter set */
	pos = buf + sizeof(struct ieee8023_hdr) + sizeof(struct ieee802_1x_hdr);
	left_len = len - sizeof(struct ieee8023_hdr) -
		sizeof(struct ieee802_1x_hdr);
	participant = ieee802_1x_mka_decode_basic_body(kay, pos, left_len);
	if (!participant)
		return -1;

	/* to skip basic parameter set */
	hdr = (struct ieee802_1x_mka_hdr *) pos;
	body_len = MKA_ALIGN_LENGTH(get_mka_param_body_len(hdr));
	if (left_len < body_len + MKA_HDR_LEN)
		return -1;
	pos += body_len + MKA_HDR_LEN;
	left_len -= body_len + MKA_HDR_LEN;

	/* check i am in the peer's peer list */
	i_in_peerlist = ieee802_1x_mka_i_in_peerlist(participant, pos,
						     left_len);
	is_in_live_peer = ieee802_1x_kay_is_in_live_peer(
		participant, participant->current_peer_id.mi);
	wpa_printf(MSG_DEBUG, "KaY: i_in_peerlist=%s is_in_live_peer=%s",
		   yes_no(i_in_peerlist), yes_no(is_in_live_peer));
	if (i_in_peerlist && !is_in_live_peer) {
		/* accept the peer as live peer */
		is_in_potential_peer = ieee802_1x_kay_is_in_potential_peer(
			participant, participant->current_peer_id.mi);
		if (is_in_potential_peer) {
			if (!ieee802_1x_kay_move_live_peer(
				    participant,
				    participant->current_peer_id.mi,
				    be_to_host32(participant->
						 current_peer_id.mn)))
				return -1;
		} else if (!ieee802_1x_kay_create_live_peer(
				   participant, participant->current_peer_id.mi,
				   be_to_host32(participant->
						current_peer_id.mn))) {
				return -1;
		}

		/* An SCI identifies a station and a participant uses one MI at
		 * a time, so two live_peers entries sharing an SCI can only be
		 * the same peer under an old and a new MI. The stale entry
		 * lingers until MKA_LIFE_TIME and, as key server, starves
		 * all_receiving. Stale MKPDUs are already rejected by MN replay
		 * protection, so evict it now. */
		dl_list_for_each_safe(peer, pre_peer, &participant->live_peers,
				      struct ieee802_1x_kay_peer, list) {
			if (os_memcmp(peer->mi,
				      participant->current_peer_id.mi,
				      MI_LEN) == 0)
				continue;
			if (!sci_equal(&peer->sci,
				       &participant->current_peer_sci))
				continue;
			wpa_printf(MSG_DEBUG,
				   "KaY: Evict stale same-SCI live peer superseded by new MI");
			wpa_hexdump(MSG_DEBUG, "\tMI: ", peer->mi,
				    sizeof(peer->mi));
			ieee802_1x_kay_deref_receive_sc(kay, &peer->sci);
			dl_list_del(&peer->list);
			os_free(peer);
		}

		ieee802_1x_kay_elect_key_server(participant, false);
		/* A new live peer may change which CA should own the controlled
		 * port (initial claim or revertive fail-back to primary). */
		ieee802_1x_kay_reconcile_principal(participant->kay);
	}

	/*
	 * Handle other parameter set than basic parameter set.
	 * Each parameter set should be present only once.
	 */
	peer = ieee802_1x_kay_get_live_peer(participant,
					    participant->current_peer_id.mi);
	if (peer) {
		peer->sak_used = peer->sak_txed = peer->old_sak_txed = false;
	}
	for (i = 0; i < 256; i++)
		handled[i] = false;

	handled[0] = true;
	for (; left_len > MKA_HDR_LEN + DEFAULT_ICV_LEN;
	     pos += body_len + MKA_HDR_LEN,
		     left_len -= body_len + MKA_HDR_LEN) {
		hdr = (struct ieee802_1x_mka_hdr *) pos;
		body_len = MKA_ALIGN_LENGTH(get_mka_param_body_len(hdr));
		body_type = get_mka_param_body_type(hdr);

		if (body_type == MKA_ICV_INDICATOR)
			return 0;

		if (kay->mka_version == MKA_VERSION_1 && body_type == MKA_XPN) {
			wpa_printf(MSG_DEBUG, "MKA_XPN (type 8) hasn't been supported in MKA VERSION 1");
			continue;
		}

		if (left_len < (MKA_HDR_LEN + body_len + DEFAULT_ICV_LEN)) {
			wpa_printf(MSG_ERROR,
				   "KaY: MKA Peer Packet Body Length (%zu bytes) is less than the Parameter Set Header Length (%zu bytes) + the Parameter Set Body Length (%zu bytes) + %d bytes of ICV",
				   left_len, MKA_HDR_LEN,
				   body_len, DEFAULT_ICV_LEN);
			return -1;
		}

		if (handled[body_type]) {
			wpa_printf(MSG_DEBUG,
				   "KaY: Ignore duplicated body type %u",
				   body_type);
			continue;
		}

		handled[body_type] = true;
		if (body_type == MKA_SAK_USE && !i_in_peerlist)
			continue;
		if (body_type < ARRAY_SIZE(mka_body_handler) &&
		    mka_body_handler[body_type].body_rx) {
			if (mka_body_handler[body_type].body_rx
				(participant, pos, left_len) != 0) {
				/* Handle parameter set failure */
				if (body_type != MKA_SAK_USE) {
					wpa_printf(MSG_INFO,
						   "KaY: Discarding Rx MKPDU: decode of parameter set type (%d) failed",
						   body_type);
					return -1;
				}

				/* Ideally DIST-SAK should be processed before
				 * SAK-USE. Unfortunately IEEE Std 802.1X-2010,
				 * 11.11.3 (Encoding MKPDUs) states SAK-USE(3)
				 * must always be encoded before DIST-SAK(4).
				 * Rather than redesigning mka_body_handler so
				 * that it somehow processes DIST-SAK before
				 * SAK-USE, just ignore SAK-USE failures if
				 * DIST-SAK is also present in this MKPDU. */
				bad_sak_use = true;
			}
		} else {
			wpa_printf(MSG_ERROR,
				   "KaY: The body type %d is not supported in this MKA version %d",
				   body_type, MKA_VERSION_ID);
		}
	}

	if (bad_sak_use && !handled[MKA_DISTRIBUTED_SAK]) {
		wpa_printf(MSG_INFO,
			   "KaY: Discarding Rx MKPDU: decode of parameter set type (%d) failed",
			   MKA_SAK_USE);
		if (!reset_participant_mi(participant))
			wpa_printf(MSG_DEBUG, "KaY: Could not update mi");
		else
			wpa_printf(MSG_DEBUG,
				   "KaY: Selected a new random MI: %s",
				   mi_txt(participant->mi));
		return -1;
	}

	peer = ieee802_1x_kay_get_live_peer(participant,
					    participant->current_peer_id.mi);
	if (peer) {
		/* Liveness depends on acknowledgment of this CA's recent MI/MN,
		 * not on SAK Use presence or key readiness. Renew only after
		 * parameter processing succeeds. */
		if (i_in_peerlist) {
			wpa_printf(MSG_DEBUG, "KaY: Update live peer watchdog");
			peer->expire = time(NULL) + MKA_LIFE_TIME / 1000;
		}
	} else {
		/* MKPDU is from new or potential peer */
		peer = ieee802_1x_kay_get_peer(participant,
					       participant->current_peer_id.mi);
		if (!peer) {
			wpa_printf(MSG_DEBUG, "KaY: No peer entry found");
			return -1;
		}

		/* Do not update potential peer watchdog. Per IEEE Std
		 * 802.1X-2010, 9.4.3, potential peers need to show liveness by
		 * including our MI/MN in their transmitted MKPDU (within
		 * potential or live parameter sets). Whena potential peer does
		 * include our MI/MN in an MKPDU, we respond by moving the peer
		 * from 'potential_peers' to 'live_peers'. */
	}

	kay->active = true;
	participant->retry_count = 0;
	participant->active = true;
	if (peer && !i_in_peerlist)
		peer->sak_used = peer->sak_txed = peer->old_sak_txed = false;
	ieee802_1x_cp_sm_step(kay->cp);

	return 0;
}



static void kay_l2_receive(void *ctx, const u8 *src_addr, const u8 *buf,
			   size_t len)
{
	struct ieee802_1x_kay *kay = ctx;
	struct ieee8023_hdr *eth_hdr;
	struct ieee802_1x_hdr *eapol_hdr;
	size_t calc_len;

	/* IEEE Std 802.1X-2010, 11.4 (Validation of received EAPOL PDUs) */

	/* must contain at least ieee8023_hdr + ieee802_1x_hdr */
	if (len < sizeof(*eth_hdr) + sizeof(*eapol_hdr)) {
		wpa_printf(MSG_MSGDUMP, "KaY: EAPOL frame too short (%lu)",
			   (unsigned long) len);
		return;
	}

	eth_hdr = (struct ieee8023_hdr *) buf;
	eapol_hdr = (struct ieee802_1x_hdr *) (eth_hdr + 1);
	calc_len = sizeof(*eth_hdr) + sizeof(*eapol_hdr) +
		be_to_host16(eapol_hdr->length);
	if (len < calc_len) {
		wpa_printf(MSG_MSGDUMP, "KaY: EAPOL MPDU is invalid: (received len %lu, calculated len %lu, EAPOL length %u)",
			   (unsigned long) len,
			   (unsigned long) calc_len,
			   be_to_host16(eapol_hdr->length));
		return;
	}
	if (len > calc_len) {
		wpa_hexdump(MSG_DEBUG,
			    "KaY: Ignore extra octets following the Packey Body field",
			    &buf[calc_len], len - calc_len);
		len = calc_len;
	}

	if (eapol_hdr->version < EAPOL_VERSION) {
		wpa_printf(MSG_MSGDUMP, "KaY: version %d does not support MKA",
			   eapol_hdr->version);
		return;
	}
	if (be_to_host16(eth_hdr->ethertype) != ETH_P_PAE ||
	    eapol_hdr->type != IEEE802_1X_TYPE_EAPOL_MKA)
		return; /* ignore other EAPOL types silently here */

	wpa_hexdump(MSG_DEBUG, "KaY: RX EAPOL-MKA", buf, len);
	if (dl_list_empty(&kay->participant_list)) {
		wpa_printf(MSG_ERROR,
			   "KaY: No MKA participant instance - ignore EAPOL-MKA");
		return;
	}

	ieee802_1x_kay_decode_mkpdu(kay, buf, len);
}


/**
 * ieee802_1x_kay_init -
 */
struct ieee802_1x_kay *
ieee802_1x_kay_init(struct ieee802_1x_kay_ctx *ctx, enum macsec_policy policy,
		    int macsec_ciphersuite, enum confidentiality_offset macsec_offset,
		    bool macsec_include_sci,
		    bool macsec_replay_protect, u32 macsec_replay_window,
		    int mka_rekey_period,
		    u16 port, u8 priority, const char *ifname, const u8 *addr)
{
	struct ieee802_1x_kay *kay;

	wpa_printf(MSG_DEBUG, "KaY: Initialize - ifname=%s addr=" MACSTR
		   " port=%u priority=%u",
		   ifname, MAC2STR(addr), port, priority);
	kay = os_zalloc(sizeof(*kay));
	if (!kay) {
		wpa_printf(MSG_ERROR, "KaY-%s: out of memory", __func__);
		os_free(ctx);
		return NULL;
	}

	kay->ctx = ctx;

	kay->enable = true;
	kay->active = false;

	kay->authenticated = false;
	kay->secured = false;
	kay->failed = false;
	kay->policy = policy;

	os_strlcpy(kay->if_name, ifname, IFNAMSIZ);
	os_memcpy(kay->actor_sci.addr, addr, ETH_ALEN);
	kay->actor_sci.port = host_to_be16(port ? port : 0x0001);
	wpa_printf(MSG_DEBUG, "KaY: Generated SCI: %s",
		   sci_txt(&kay->actor_sci));

	/* While actor acts as a key server, shall distribute sakey */
	kay->dist_kn = 1;
	kay->dist_an = 0;
	kay->dist_time = 0;

	kay->macsec_csindex = macsec_ciphersuite;
	kay->macsec_cs_id = cipher_suite_tbl[kay->macsec_csindex].id;
	kay->pn_exhaustion = cipher_suite_tbl[kay->macsec_csindex].pn_exhaustion;
	kay->mka_algindex = DEFAULT_MKA_ALG_INDEX;
	kay->mka_version = MKA_VERSION_ID;

	kay->mka_rekey_period = mka_rekey_period;

	os_memcpy(kay->algo_agility, mka_algo_agility,
		  sizeof(kay->algo_agility));

	dl_list_init(&kay->participant_list);
	dl_list_init(&kay->rxsc_list);
	dl_list_init(&kay->sak_list);
	kay->txsc = NULL;
	if (policy != DO_NOT_SECURE &&
	    secy_get_capability(kay, &kay->macsec_capable) < 0)
		goto error;

	if (policy == DO_NOT_SECURE ||
	    kay->macsec_capable == MACSEC_CAP_NOT_IMPLEMENTED) {
		kay->macsec_capable = MACSEC_CAP_NOT_IMPLEMENTED;
		kay->macsec_desired = false;
		kay->macsec_protect = false;
		kay->macsec_encrypt = false;
		kay->macsec_validate = Disabled;
		kay->macsec_replay_protect = false;
		kay->macsec_include_sci = false;
		kay->macsec_replay_window = 0;
		kay->macsec_confidentiality = CONFIDENTIALITY_NONE;
		kay->mka_hello_time = MKA_HELLO_TIME;
	} else {
		kay->macsec_desired = true;
		kay->macsec_protect = true;
		if (kay->macsec_capable >= MACSEC_CAP_INTEG_AND_CONF &&
		    policy == SHOULD_ENCRYPT) {
			kay->macsec_encrypt = true;
			kay->macsec_confidentiality = macsec_offset;
		} else { /* SHOULD_SECURE */
			kay->macsec_encrypt = false;
			kay->macsec_confidentiality = CONFIDENTIALITY_NONE;
		}
		kay->macsec_validate = Strict;
		kay->macsec_include_sci = macsec_include_sci;
		kay->macsec_replay_protect = macsec_replay_protect;
		kay->macsec_replay_window = macsec_replay_window;
		kay->mka_hello_time = MKA_HELLO_TIME;
	}

	wpa_printf(MSG_DEBUG, "KaY: state machine created");

	/* Initialize the SecY must be prio to CP, as CP will control SecY */
	if (secy_init_macsec(kay) < 0) {
		wpa_printf(MSG_DEBUG, "KaY: Could not initialize MACsec");
		goto error;
	}

	wpa_printf(MSG_DEBUG, "KaY: secy init macsec done");

	enum max_sa_per_sc max;
	if (secy_get_max_sa_per_sc( kay, &max ) < 0){
		wpa_printf(MSG_ERROR, "KaY: Could not determine max SAs per SC");
		goto error;
	}
	kay->max_sa_per_sc = max;

	/* 
	 * If the maximum SAs per SC is not the default, the actor_priority
	 * is forced to the highest value of 0 so it can be elected as key
	 * server and control the AN assignments to within the supported limit
	 */
	if (max != MAX_SA_PER_SC_4)
		priority = DEFAULT_PRIO_HIGHEST;
	kay->actor_priority = priority;

	/* init CP */
	kay->cp = ieee802_1x_cp_sm_init(kay);
	if (kay->cp == NULL)
		goto error;

	if (policy == DO_NOT_SECURE) {
		ieee802_1x_cp_connect_authenticated(kay->cp);
		ieee802_1x_cp_sm_step(kay->cp);
	} else {
		kay->l2_mka = l2_packet_init(kay->if_name, NULL, ETH_P_PAE,
					     kay_l2_receive, kay, 1);
		if (kay->l2_mka == NULL) {
			wpa_printf(MSG_WARNING,
				   "KaY: Failed to initialize L2 packet processing for MKA packet");
			goto error;
		}
	}

	return kay;

error:
	ieee802_1x_kay_deinit(kay);
	return NULL;
}


/**
 * ieee802_1x_kay_deinit -
 */
void
ieee802_1x_kay_deinit(struct ieee802_1x_kay *kay)
{
	struct ieee802_1x_mka_participant *participant;

	if (!kay)
		return;

	wpa_printf(MSG_DEBUG, "KaY: state machine removed");

	eloop_cancel_timeout(ieee802_1x_kay_deferred_rekey, kay, NULL);

	while (!dl_list_empty(&kay->participant_list)) {
		participant = dl_list_entry(kay->participant_list.next,
					    struct ieee802_1x_mka_participant,
					    list);
		ieee802_1x_kay_delete_mka(kay, &participant->ckn);
	}

	ieee802_1x_cp_sm_deinit(kay->cp);
	secy_deinit_macsec(kay);

	if (kay->l2_mka) {
		l2_packet_deinit(kay->l2_mka);
		kay->l2_mka = NULL;
	}

	os_free(kay->ctx);
	os_free(kay);
}


static const char * mode_txt(enum mka_created_mode mode)
{
	switch (mode) {
	case PSK:
		return "PSK";
	case EAP_EXCHANGE:
		return "EAP";
	}

	return "?";
}


/**
 * ieee802_1x_kay_create_mka -
 */
struct ieee802_1x_mka_participant *
ieee802_1x_kay_create_mka(struct ieee802_1x_kay *kay,
			  const struct mka_key_name *ckn,
			  const struct mka_key *cak, u32 life,
			  enum mka_created_mode mode, bool is_authenticator)
{
	struct ieee802_1x_mka_participant *participant;
	unsigned int usecs;

	wpa_printf(MSG_DEBUG,
		   "KaY: Create MKA (ifname=%s mode=%s authenticator=%s)",
		   kay->if_name, mode_txt(mode), yes_no(is_authenticator));

	if (!kay || !ckn || !cak) {
		wpa_printf(MSG_ERROR, "KaY: ckn or cak is null");
		return NULL;
	}

	if (cak->len != 16 && cak->len != 32) {
		wpa_printf(MSG_ERROR, "KaY: Unexpected CAK length %u",
			   (unsigned int) cak->len);
		return NULL;
	}
	if (ckn->len > MAX_CKN_LEN) {
		wpa_printf(MSG_ERROR, "KaY: CKN is out of range (>32 bytes)");
		return NULL;
	}
	if (!kay->enable) {
		wpa_printf(MSG_ERROR, "KaY: Now is at disable state");
		return NULL;
	}

	/* A CKN uniquely identifies a CA, so refuse a second participant for a
	 * CKN that is already active. */
	if (ieee802_1x_kay_get_participant(kay, ckn->name, ckn->len)) {
		wpa_printf(MSG_INFO,
			   "KaY: participant for this CKN already exists");
		return NULL;
	}

	participant = os_zalloc(sizeof(*participant));
	if (!participant) {
		wpa_printf(MSG_ERROR, "KaY-%s: out of memory", __func__);
		return NULL;
	}

	participant->ckn.len = ckn->len;
	os_memcpy(participant->ckn.name, ckn->name, ckn->len);
	wpa_hexdump(MSG_DEBUG, "KaY: CKN", participant->ckn.name,
		    participant->ckn.len);
	participant->cak.len = cak->len;
	os_memcpy(participant->cak.key, cak->key, cak->len);
	wpa_hexdump_key(MSG_DEBUG, "KaY: CAK", participant->cak.key,
			participant->cak.len);
	if (life)
		participant->cak_life = life + time(NULL);

	switch (mode) {
	case EAP_EXCHANGE:
		if (is_authenticator) {
			participant->is_obliged_key_server = true;
			participant->can_be_key_server = true;
			participant->is_key_server = true;

			/* Only seed the shared key-server bookkeeping if this
			 * participant will become the principal. */
			if (!ieee802_1x_kay_get_principal_participant(kay)) {
				os_memcpy(&kay->key_server_sci,
					  &kay->actor_sci,
					  sizeof(kay->key_server_sci));
				kay->key_server_priority = kay->actor_priority;
			}
			participant->is_elected = true;
		} else {
			participant->is_obliged_key_server = false;
			participant->can_be_key_server = false;
			participant->is_key_server = false;
			participant->is_elected = true;
		}
		break;

	default:
		participant->is_obliged_key_server = false;
		participant->can_be_key_server = true;
		participant->is_key_server = true;
		participant->is_elected = false;
		break;
	}

	participant->cached = false;

	participant->active = false;
	participant->retain = false;
	participant->activate = DEFAULT;

	dl_list_init(&participant->live_peers);
	dl_list_init(&participant->potential_peers);

	participant->retry_count = 0;
	participant->kay = kay;

	if (!reset_participant_mi(participant))
		goto fail;
	wpa_printf(MSG_DEBUG, "KaY: Selected random MI: %s",
		   mi_txt(participant->mi));

	participant->to_dist_sak = false;
	participant->to_use_sak = false;
	participant->new_sak = false;
	/* to derive KEK from CAK and CKN */
	participant->kek.len = participant->cak.len;
	if (mka_alg_tbl[kay->mka_algindex].kek_trfm(participant->cak.key,
						    participant->cak.len,
						    participant->ckn.name,
						    participant->ckn.len,
						    participant->kek.key,
						    participant->kek.len)) {
		wpa_printf(MSG_ERROR, "KaY: KEK derivation failed");
		goto fail;
	}
	wpa_hexdump_key(MSG_DEBUG, "KaY: Derived KEK",
			participant->kek.key, participant->kek.len);

	/* to derive ICK from CAK and CKN */
	participant->ick.len = participant->cak.len;
	if (mka_alg_tbl[kay->mka_algindex].ick_trfm(participant->cak.key,
						    participant->cak.len,
						    participant->ckn.name,
						    participant->ckn.len,
						    participant->ick.key,
						    participant->ick.len)) {
		wpa_printf(MSG_ERROR, "KaY: ICK derivation failed");
		goto fail;
	}
	wpa_hexdump_key(MSG_DEBUG, "KaY: Derived ICK",
			participant->ick.key, participant->ick.len);

	/* The transmit/receive SCs are per-port SecY state shared by all
	 * participants; create the transmit SC once, on the first one. */
	if (!kay->txsc) {
		kay->txsc = ieee802_1x_kay_init_transmit_sc(&kay->actor_sci);
		if (!kay->txsc)
			goto fail;
		if (secy_create_transmit_sc(kay, kay->txsc)) {
			ieee802_1x_kay_deinit_transmit_sc(kay, kay->txsc);
			kay->txsc = NULL;
			goto fail;
		}
	}
	secy_cp_control_protect_frames(kay, kay->macsec_protect);
	secy_cp_control_current_cipher_suite(kay, kay->macsec_cs_id);
	secy_cp_control_replay(kay, kay->macsec_replay_protect,
			       kay->macsec_replay_window);
	dl_list_add(&kay->participant_list, &participant->list);

	usecs = os_random() % (kay->mka_hello_time * 1000);
	eloop_register_timeout(0, usecs, ieee802_1x_participant_timer,
			       participant, NULL);

	/* Disable MKA lifetime for PSK mode.
	 * The peer(s) can take a long time to come up, because we
	 * create a "standby" MKA, and we need it to remain live until
	 * some peer appears.
	 */
	if (mode != PSK) {
		participant->mka_life = MKA_LIFE_TIME / 1000 + time(NULL) +
			usecs / 1000000;
	}
	participant->mode = mode;

	return participant;

fail:
	os_free(participant);
	return NULL;
}


/**
 * ieee802_1x_kay_delete_mka -
 */
void
ieee802_1x_kay_delete_mka(struct ieee802_1x_kay *kay, struct mka_key_name *ckn)
{
	struct ieee802_1x_mka_participant *participant;
	struct ieee802_1x_kay_peer *peer;

	if (!kay || !ckn)
		return;

	wpa_printf(MSG_DEBUG, "KaY: participant removed");

	/* get the participant */
	participant = ieee802_1x_kay_get_participant(kay, ckn->name, ckn->len);
	if (!participant) {
		wpa_hexdump(MSG_DEBUG, "KaY: participant is not found",
			    ckn->name, ckn->len);
		return;
	}

	eloop_cancel_timeout(ieee802_1x_participant_timer, participant, NULL);
	dl_list_del(&participant->list);

	/* Block incumbent retention before freeing this CA. CP-owned SAKs
	 * survive while a live sibling CA can carry the port. */
	participant->active = false;
	ieee802_1x_kay_reconcile_principal(kay);

	/* each live peer holds a reference on a shared receive SC */
	while (!dl_list_empty(&participant->live_peers)) {
		peer = dl_list_entry(participant->live_peers.next,
				     struct ieee802_1x_kay_peer, list);
		ieee802_1x_kay_deref_receive_sc(kay, &peer->sci);
		dl_list_del(&peer->list);
		os_free(peer);
	}

	/* remove potential peer */
	while (!dl_list_empty(&participant->potential_peers)) {
		peer = dl_list_entry(participant->potential_peers.next,
				     struct ieee802_1x_kay_peer, list);
		dl_list_del(&peer->list);
		os_free(peer);
	}

	/* Shared per-port SecY state: tear the transmit SC down only when the
	 * last participant is removed. */
	if (dl_list_empty(&kay->participant_list) && kay->txsc) {
		ieee802_1x_kay_deinit_transmit_sc(kay, kay->txsc);
		kay->txsc = NULL;
	}

	os_memset(&participant->cak, 0, sizeof(participant->cak));
	os_memset(&participant->kek, 0, sizeof(participant->kek));
	os_memset(&participant->ick, 0, sizeof(participant->ick));
	os_free(participant);
}


int ieee802_1x_kay_request_mka_delete(struct ieee802_1x_kay *kay,
				     struct mka_key_name *ckn)
{
	struct ieee802_1x_mka_participant *participant;

	participant = ieee802_1x_kay_get_participant(kay, ckn->name, ckn->len);
	if (participant && participant->delete_pending)
		return 0;
	if (!participant ||
	    !ieee802_1x_kay_draining_rekey(participant, time(NULL))) {
		ieee802_1x_kay_delete_mka(kay, ckn);
		return 0;
	}
	if (os_get_reltime(&participant->delete_requested) < 0) {
		wpa_printf(MSG_ERROR,
			   "KaY: %s: Could not queue planned MKA removal",
			   kay->if_name);
		return -1;
	}
	participant->delete_pending = true;
	wpa_printf(MSG_INFO, "KaY: %s: Planned MKA removal waiting for rekey",
		   kay->if_name);
	return 0;
}


/**
 * ieee802_1x_kay_mka_participate -
 */
void ieee802_1x_kay_mka_participate(struct ieee802_1x_kay *kay,
				    struct mka_key_name *ckn, bool status)
{
	struct ieee802_1x_mka_participant *participant;

	if (!kay || !ckn)
		return;

	participant = ieee802_1x_kay_get_participant(kay, ckn->name, ckn->len);
	if (!participant)
		return;

	participant->active = status;
}


/**
 * ieee802_1x_kay_new_sak - Request a rekey on the controlled-port owner
 *
 * Only the principal key server distributes SAKs, so setting the request on a
 * non-key-server would be silently dropped by the participant timer. Report
 * that as a failure instead of a no-op success.
 */
int
ieee802_1x_kay_new_sak(struct ieee802_1x_kay *kay)
{
	struct ieee802_1x_mka_participant *participant;

	if (!kay)
		return -1;

	participant = ieee802_1x_kay_get_principal_participant(kay);
	if (!participant)
		return -1;

	if (!participant->is_key_server) {
		wpa_printf(MSG_INFO,
			   "KaY: Not the key server - cannot force a rekey");
		return -1;
	}

	participant->new_sak = true;
	wpa_printf(MSG_DEBUG, "KaY: new SAK signal");

	return 0;
}


/**
 * ieee802_1x_kay_change_cipher_suite -
 */
int
ieee802_1x_kay_change_cipher_suite(struct ieee802_1x_kay *kay,
				   unsigned int cs_index)
{
	struct ieee802_1x_mka_participant *participant;
	enum macsec_cap secy_cap;

	if (!kay)
		return -1;

	if (cs_index >= CS_TABLE_SIZE) {
		wpa_printf(MSG_ERROR,
			   "KaY: Configured cipher suite index is out of range");
		return -1;
	}
	if (kay->macsec_csindex == cs_index)
		return -2;

	if (cs_index == 0)
		kay->macsec_desired = false;

	kay->macsec_csindex = cs_index;
	kay->macsec_cs_id = cipher_suite_tbl[kay->macsec_csindex].id;
	kay->macsec_capable = cipher_suite_tbl[kay->macsec_csindex].capable;

	if (secy_get_capability(kay, &secy_cap) < 0)
		return -3;

	if (kay->macsec_capable > secy_cap)
		kay->macsec_capable = secy_cap;

	participant = ieee802_1x_kay_get_principal_participant(kay);
	if (participant) {
		wpa_printf(MSG_INFO, "KaY: Cipher Suite changed");
		participant->new_sak = true;
	}

	return 0;
}


#ifdef CONFIG_CTRL_IFACE

/**
 * ieee802_1x_kay_get_status - Get IEEE 802.1X KaY status details
 * @sm: Pointer to KaY allocated with ieee802_1x_kay_init()
 * @buf: Buffer for status information
 * @buflen: Maximum buffer length
 * @verbose: Whether to include verbose status information
 * Returns: Number of bytes written to buf.
 *
 * Query KaY status information. This function fills in a text area with current
 * status information. If the buffer (buf) is not large enough, status
 * information will be truncated to fit the buffer.
 */
int ieee802_1x_kay_get_status(struct ieee802_1x_kay *kay, char *buf,
			      size_t buflen)
{
	char *pos, *end;
	int res, count;
	struct ieee802_1x_mka_participant *p;
	struct ieee802_1x_mka_participant *principal;

	if (!kay)
		return 0;

	pos = buf;
	end = buf + buflen;

	principal = ieee802_1x_kay_get_principal_participant(kay);

	res = os_snprintf(pos, end - pos,
			  "PAE KaY status=%s\n"
			  "Authenticated=%s\n"
			  "Secured=%s\n"
			  "Failed=%s\n"
			  "Actor Priority=%u\n"
			  "Key Server Priority=%u\n"
			  "Is Key Server=%s\n"
			  "Number of Keys Distributed=%u\n"
			  "Number of Keys Received=%u\n"
			  "MKA Hello Time=%u\n",
			  kay->active ? "Active" : "Not-Active",
			  kay->authenticated ? "Yes" : "No",
			  kay->secured ? "Yes" : "No",
			  kay->failed ? "Yes" : "No",
			  kay->actor_priority,
			  kay->key_server_priority,
			  (principal && principal->is_key_server) ?
				"Yes" : "No",
			  kay->dist_kn - 1,
			  kay->rcvd_keys,
			  kay->mka_hello_time);
	if (os_snprintf_error(end - pos, res))
		return 0;
	pos += res;

	res = os_snprintf(pos, end - pos,
			  "actor_sci=%s\n", sci_txt(&kay->actor_sci));
	if (os_snprintf_error(end - pos, res))
		return end - pos;
	pos += res;

	res = os_snprintf(pos, end - pos,
			  "key_server_sci=%s\n", sci_txt(&kay->key_server_sci));
	if (os_snprintf_error(end - pos, res))
		return end - pos;
	pos += res;

	count = 0;
	dl_list_for_each(p, &kay->participant_list,
			 struct ieee802_1x_mka_participant, list) {
		char *pos2 = pos;

		res = os_snprintf(pos2, end - pos2, "participant_idx=%d\nckn=",
			count);
		if (os_snprintf_error(end - pos2, res))
			return end - pos;
		pos2 += res;
		count++;

		pos2 += wpa_snprintf_hex(pos2, end - pos2, p->ckn.name,
					 p->ckn.len);

		res = os_snprintf(pos2, end - pos2,
				  "\nmi=%s\n"
				  "mn=%u\n"
				  "active=%s\n"
				  "retain=%s\n"
				  "is_principal=%s\n"
				  "is_primary=%s\n"
				  "live_peers=%u\n"
				  "potential_peers=%u\n"
				  "is_key_server=%s\n"
				  "is_elected=%s\n",
				  mi_txt(p->mi), p->mn,
				  yes_no(p->active),
				  yes_no(p->retain),
				  yes_no(p == kay->principal_participant),
				  yes_no(p->is_primary),
				  dl_list_len(&p->live_peers),
				  dl_list_len(&p->potential_peers),
				  yes_no(p->is_key_server),
				  yes_no(p->is_elected));
		if (os_snprintf_error(end - pos2, res))
			return end - pos;
		pos2 += res;
		pos = pos2;
	}

	return pos - buf;
}

/**
 * ieee802_1x_kay_get_macsec - Get IEEE 802.1X KaY MACsec details
 * @sm: Pointer to KaY allocated with ieee802_1x_kay_init()
 * @buf: Buffer for status information
 * @buflen: Maximum buffer length
 * @verbose: Whether to include verbose status information
 * Returns: Number of bytes written to buf.
 *
 * Query KaY status information. This function fills in a text area with current
 * MACsec information. If the buffer (buf) is not large enough, MACsec
 * information will be truncated to fit the buffer.
 */
int ieee802_1x_kay_get_macsec(struct ieee802_1x_kay *kay, char *buf,
			         size_t buflen)
{
	struct transmit_sa *txsa;
	struct receive_sc *rxsc;
	struct receive_sa *rxsa;
	size_t len = 0;

	if (!kay || !buflen)
		return 0;

	len += wpa_scnprintf(buf + len, buflen - len,
			     "Cipher Suite: %s\tEncryption: %s\n",
			     cipher_suite_tbl[kay->macsec_csindex].name,
			     yes_no(kay->macsec_encrypt));

	len += wpa_scnprintf(buf + len, buflen - len,
			     "Include SCI: %s\n",
			     yes_no(kay->macsec_include_sci));

	len += wpa_scnprintf(buf + len, buflen - len,
			     "Replay Protect: %s\tReplay Window: %u\n",
			     yes_no(kay->macsec_replay_protect), kay->macsec_replay_window);

	/* The transmit SC and receive SCs are per-port SecY state shared by all
	 * participants, so report them once for the KaY rather than per CA. */
	if (kay->txsc) {
		len += wpa_scnprintf(buf + len, buflen - len,
				     "\tTXSC: %s\n",
				     sci_txt(&kay->txsc->sci));

		dl_list_for_each(txsa, &kay->txsc->sa_list,
				 struct transmit_sa, list) {
			if (len == buflen - 1)
				return len;
			len += wpa_scnprintf(buf + len, buflen - len,
					     "\t\tAN: %u\tActive: %s\tPN: %" PRIu64 "\n",
					     txsa->an, yes_no(txsa->in_use),
					     txsa->next_pn);
		}
	}

	dl_list_for_each(rxsc, &kay->rxsc_list, struct receive_sc,
			 list) {
		if (len == buflen - 1)
			return len;
		len += wpa_scnprintf(buf + len, buflen - len,
				     "\tRXSC: %s\n",
				     sci_txt(&rxsc->sci));

		dl_list_for_each(rxsa, &rxsc->sa_list, struct receive_sa,
				 list) {
			if (len == buflen - 1)
				return len;
			len += wpa_scnprintf(buf + len, buflen - len,
					     "\t\tAN: %u\tActive: %s\tPN: %" PRIu64 "\n",
					     rxsa->an, yes_no(rxsa->in_use),
					     rxsa->next_pn);
		}
	}

	return len;
}


static const char * true_false(bool val)
{
	return val ? "true" : "false";
}


static const char * activate_control_txt(enum activate_ctrl activate)
{
	switch (activate) {
	case DEFAULT:
		return "default";
	case DISABLED:
		return "disabled";
	case ON_OPER_UP:
		return "onOperUp";
	case ALWAYS:
		return "always";
	}

	return "?";
}


static char * mka_mib_peer(struct dl_list *peers, bool live, char *buf,
			   char *end)
{
	char *pos = buf;
	struct ieee802_1x_kay_peer *p;
	int res;

	dl_list_for_each(p, peers, struct ieee802_1x_kay_peer, list) {
		res = os_snprintf(pos, end - pos,
				  "ieee8021XKayMkaPeerListMI=%s\n"
				  "ieee8021XKayMkaPeerListMN=%u\n"
				  "ieee8021XKayMkaPeerListType=%u\n"
				  "ieee8021XKayMkaPeerListSCI=%s\n",
				  mi_txt(p->mi),
				  p->mn,
				  live ? 1 : 2,
				  sci_txt(&p->sci));
		if (os_snprintf_error(end - pos, res))
			return pos;
		pos += res;
	}

	return pos;
}


int ieee802_1x_kay_get_mib(struct ieee802_1x_kay *kay, char *buf,
			   size_t buflen)
{
	char *pos, *end;
	int res;
	struct ieee802_1x_mka_participant *p;

	if (!kay)
		return 0;

	pos = buf;
	end = buf + buflen;

	dl_list_for_each(p, &kay->participant_list,
			 struct ieee802_1x_mka_participant, list) {
		char *pos2 = pos;

		res = os_snprintf(pos2, end - pos2, "ieee8021XKayMkaPartCKN=");
		if (os_snprintf_error(buflen, res))
			return end - pos;
		pos2 += res;

		pos2 += wpa_snprintf_hex(pos2, end - pos2, p->ckn.name,
					 p->ckn.len);

		res = os_snprintf(pos2, end - pos2,
				  "\nieee8021XKayMkaPartCached=%s\n"
				  "ieee8021XKayMkaPartActive=%s\n"
				  "ieee8021XKayMkaPartRetain=%s\n"
				  "ieee8021XKayMkaPartActivateControl=%s\n"
				  "ieee8021XKayMkaPartPrincipal=%s\n",
				  true_false(p->cached),
				  true_false(p->active),
				  true_false(p->retain),
				  activate_control_txt(p->activate),
				  true_false(p == kay->principal_participant));
		if (os_snprintf_error(buflen, res))
			return end - pos;
		pos2 += res;
		pos = pos2;

		pos = mka_mib_peer(&p->live_peers, true, pos, end);
		pos = mka_mib_peer(&p->potential_peers, false, pos, end);
	}

	return pos - buf;
}

#endif /* CONFIG_CTRL_IFACE */
