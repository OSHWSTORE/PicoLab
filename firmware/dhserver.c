/*
 * The MIT License (MIT)
 *
 * Copyright (c) 2015 by Sergey Fetisov <fsenok@gmail.com>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#include "dhserver.h"

/* DHCP message type */
#define DHCP_DISCOVER       1
#define DHCP_OFFER          2
#define DHCP_REQUEST        3
#define DHCP_DECLINE        4
#define DHCP_ACK            5
#define DHCP_NAK            6
#define DHCP_RELEASE        7
#define DHCP_INFORM         8

/* DHCP options */
enum DHCP_OPTIONS
{
	DHCP_PAD                    = 0,
	DHCP_SUBNETMASK             = 1,
	DHCP_ROUTER                 = 3,
	DHCP_DNSSERVER              = 6,
	DHCP_HOSTNAME               = 12,
	DHCP_DNSDOMAIN              = 15,
	DHCP_MTU                    = 26,
	DHCP_BROADCAST              = 28,
	DHCP_PERFORMROUTERDISC      = 31,
	DHCP_STATICROUTE            = 33,
	DHCP_NISDOMAIN              = 40,
	DHCP_NISSERVER              = 41,
	DHCP_NTPSERVER              = 42,
	DHCP_VENDOR                 = 43,
	DHCP_IPADDRESS              = 50,
	DHCP_LEASETIME              = 51,
	DHCP_OPTIONSOVERLOADED      = 52,
	DHCP_MESSAGETYPE            = 53,
	DHCP_SERVERID               = 54,
	DHCP_PARAMETERREQUESTLIST   = 55,
	DHCP_MESSAGE                = 56,
	DHCP_MAXMESSAGESIZE         = 57,
	DHCP_RENEWALTIME            = 58,
	DHCP_REBINDTIME             = 59,
	DHCP_CLASSID                = 60,
	DHCP_CLIENTID               = 61,
	DHCP_USERCLASS              = 77,  /* RFC 3004 */
	DHCP_FQDN                   = 81,
	DHCP_DNSSEARCH              = 119, /* RFC 3397 */
	DHCP_CSR                    = 121, /* RFC 3442 */
	DHCP_MSCSR                  = 249, /* MS code for RFC 3442 */
	DHCP_END                    = 255
};

typedef struct
{
    uint8_t  dp_op;           /* packet opcode type */
    uint8_t  dp_htype;        /* hardware addr type */
    uint8_t  dp_hlen;         /* hardware addr length */
    uint8_t  dp_hops;         /* gateway hops */
    uint32_t dp_xid;          /* transaction ID */
    uint16_t dp_secs;         /* seconds since boot began */
    uint16_t dp_flags;
    uint8_t  dp_ciaddr[4];    /* client IP address */
    uint8_t  dp_yiaddr[4];    /* 'your' IP address */
    uint8_t  dp_siaddr[4];    /* server IP address */
    uint8_t  dp_giaddr[4];    /* gateway IP address */
    uint8_t  dp_chaddr[16];   /* client hardware address */
    uint8_t  dp_legacy[192];
    uint8_t  dp_magic[4];
    uint8_t  dp_options[275]; /* options area */
} DHCP_TYPE;

DHCP_TYPE dhcp_data;
static struct udp_pcb *pcb = NULL;
static const dhcp_config_t *config = NULL;

char magic_cookie[] = {0x63,0x82,0x53,0x63};

static ip4_addr_t get_ip(const uint8_t *pnt)
{
  ip4_addr_t result;
  memcpy(&result, pnt, sizeof(result));
  return result;
}

static void set_ip(uint8_t *pnt, ip4_addr_t value)
{
  memcpy(pnt, &value.addr, sizeof(value.addr));
}

static dhcp_entry_t *entry_by_ip(ip4_addr_t ip)
{
	int i;
	for (i = 0; i < config->num_entry; i++)
		if (config->entries[i].addr.addr == ip.addr)
			return &config->entries[i];
	return NULL;
}

static dhcp_entry_t *entry_by_mac(uint8_t *mac)
{
	int i;
	for (i = 0; i < config->num_entry; i++)
		if (memcmp(config->entries[i].mac, mac, 6) == 0)
			return &config->entries[i];
	return NULL;
}

static __inline bool is_vacant(dhcp_entry_t *entry)
{
	return memcmp("\0\0\0\0\0", entry->mac, 6) == 0;
}

static dhcp_entry_t *vacant_address(void)
{
	int i;
	for (i = 0; i < config->num_entry; i++)
		if (is_vacant(config->entries + i))
			return config->entries + i;
	return NULL;
}

static __inline void free_entry(dhcp_entry_t *entry)
{
	memset(entry->mac, 0, 6);
}

/* Leases never expire here, so when hosts with new (e.g. randomized) addresses have used up the
   pool, hand out the entries again in turn. Only one host is attached at a time. */
static dhcp_entry_t *recycle_address(void)
{
	static int next = 0;
	dhcp_entry_t *entry;
	if (config->num_entry <= 0) return NULL;
	entry = &config->entries[next++ % config->num_entry];
	free_entry(entry);
	return entry;
}

static uint8_t *find_dhcp_option(uint8_t *attrs, int size, uint8_t attr)
{
	int i = 0;
	while ((i + 1) < size)
	{
		/* PAD and END have no length byte */
		if (attrs[i] == DHCP_END) return NULL;
		if (attrs[i] == DHCP_PAD)
		{
			i++;
			continue;
		}
		int next = i + attrs[i + 1] + 2;
		if (next > size) return NULL;
		if (attrs[i] == attr)
			return attrs + i;
		i = next;
	}
	return NULL;
}

static int fill_options(void *dest,
	uint8_t msg_type,
	const char *domain,
	ip4_addr_t dns,
	int lease_time,
	ip4_addr_t serverid,
	ip4_addr_t router,
	ip4_addr_t subnet)
{
	uint8_t *ptr = (uint8_t *)dest;
	/* ACK message type */
	*ptr++ = 53;
	*ptr++ = 1;
	*ptr++ = msg_type;

	/* dhcp server identifier */
	*ptr++ = DHCP_SERVERID;
	*ptr++ = 4;
	set_ip(ptr, serverid);
	ptr += 4;

	/* lease time */
	*ptr++ = DHCP_LEASETIME;
	*ptr++ = 4;
	*ptr++ = (lease_time >> 24) & 0xFF;
	*ptr++ = (lease_time >> 16) & 0xFF;
	*ptr++ = (lease_time >> 8) & 0xFF;
	*ptr++ = (lease_time >> 0) & 0xFF;

	/* subnet mask */
	*ptr++ = DHCP_SUBNETMASK;
	*ptr++ = 4;
	set_ip(ptr, subnet);
	ptr += 4;

	/* router */
	if (router.addr != 0)
	{
		*ptr++ = DHCP_ROUTER;
		*ptr++ = 4;
		set_ip(ptr, router);
		ptr += 4;
	}

	/* domain name */
	if (domain != NULL)
	{
		int len = strlen(domain);
		*ptr++ = DHCP_DNSDOMAIN;
		*ptr++ = len;
		memcpy(ptr, domain, len);
		ptr += len;
	}

	/* domain name server (DNS) */
	if (dns.addr != 0)
	{
		*ptr++ = DHCP_DNSSERVER;
		*ptr++ = 4;
		set_ip(ptr, dns);
		ptr += 4;
	}

	/* end */
	*ptr++ = DHCP_END;
	return ptr - (uint8_t *)dest;
}


/*
 * RFC 2131 Section 4.1 compliant destination address selection
 */
static ip_addr_t get_dhcp_destination(struct netif *netif, const DHCP_TYPE *dhcp,
                                const ip4_addr_t *yiaddr, bool is_nak)
{
    ip4_addr_t giaddr = get_ip(dhcp->dp_giaddr);
    ip4_addr_t ciaddr = get_ip(dhcp->dp_ciaddr);
    bool giaddr_zero = ip4_addr_isany_val(giaddr);
    bool ciaddr_zero = ip4_addr_isany_val(ciaddr);
    bool broadcast_flag = (dhcp->dp_flags & htons(0x8000)) != 0;
	ip_addr_t dest_addr;

    if (!giaddr_zero) {
        // If giaddr is not zero, send to giaddr (relay agent)
        ip_addr_set_ip4_u32(&dest_addr, giaddr.addr);
        return dest_addr;
    }

    if (is_nak) {
        // RFC 2131: "In all cases, when 'giaddr' is zero,
        // the server broadcasts any DHCPNAK messages to 0xffffffff"
        goto dest_broadcast;
    }

    if (!ciaddr_zero) {
        // RFC 2131: "If the 'giaddr' field is zero and the 'ciaddr' field is nonzero,
        // then the server unicasts DHCPOFFER and DHCPACK messages to the address in 'ciaddr'"
        ip_addr_set_ip4_u32(&dest_addr, ciaddr.addr);
        return dest_addr;
    }

    if (broadcast_flag) {
        // RFC 2131: "If 'giaddr' is zero and 'ciaddr' is zero, and the broadcast bit is set,
        // then the server broadcasts DHCPOFFER and DHCPACK messages to 0xffffffff"
        goto dest_broadcast;
    }

    // RFC 2131: "If the broadcast bit is not set and 'giaddr' is zero and 'ciaddr' is zero,
    // then the server unicasts DHCPOFFER and DHCPACK messages to the client's hardware
    // address and 'yiaddr' address"
    if (yiaddr && !ip4_addr_isany(yiaddr)) {
        ip_addr_set_ip4_u32(&dest_addr, yiaddr->addr);
        // TODO: This requires ARP table manipulation to associate yiaddr with client MAC
        // For now, fall back to broadcast as this is complex to implement correctly
        goto dest_broadcast;
    }

dest_broadcast:
    ip_addr_set_ip4_u32(&dest_addr,
        ip4_addr_get_u32(netif_ip4_addr(netif)) | ~ip4_addr_get_u32(netif_ip4_netmask(netif)));
    return dest_addr;

}

/* Turns the received request in dhcp_data into a reply and sends it */
static void send_reply(struct udp_pcb *upcb, struct netif *netif, uint8_t msg_type,
	const dhcp_entry_t *entry, u16_t port)
{
	struct pbuf *pp;
	ip_addr_t dest_addr;
	bool is_nak = msg_type == DHCP_NAK;

	dhcp_data.dp_op = 2; /* reply */
	dhcp_data.dp_secs = 0;
	dhcp_data.dp_flags = 0;
	memset(dhcp_data.dp_yiaddr, 0, sizeof(dhcp_data.dp_yiaddr));
	memset(dhcp_data.dp_siaddr, 0, sizeof(dhcp_data.dp_siaddr));
	memset(dhcp_data.dp_legacy, 0, sizeof(dhcp_data.dp_legacy));
	memcpy(dhcp_data.dp_magic, magic_cookie, 4);
	memset(dhcp_data.dp_options, 0, sizeof(dhcp_data.dp_options));

	if (is_nak)
	{
		/* A NAK carries no address and no lease parameters */
		uint8_t *opt = dhcp_data.dp_options;
		memset(dhcp_data.dp_ciaddr, 0, sizeof(dhcp_data.dp_ciaddr));
		*opt++ = DHCP_MESSAGETYPE;
		*opt++ = 1;
		*opt++ = DHCP_NAK;
		*opt++ = DHCP_SERVERID;
		*opt++ = 4;
		set_ip(opt, *netif_ip4_addr(netif));
		opt += 4;
		*opt = DHCP_END;
	}
	else
	{
		set_ip(dhcp_data.dp_yiaddr, entry->addr);
		fill_options(dhcp_data.dp_options,
			msg_type,
			config->domain,
			config->dns,
			entry->lease,
			*netif_ip4_addr(netif),
			config->router,
			*netif_ip4_netmask(netif));
	}

	pp = pbuf_alloc(PBUF_TRANSPORT, sizeof(dhcp_data), PBUF_POOL);
	if (pp == NULL) return;
	pbuf_take(pp, &dhcp_data, sizeof(dhcp_data));
	/* RFC 2131 compliant destination selection */
	dest_addr = get_dhcp_destination(netif, &dhcp_data, is_nak ? NULL : &entry->addr, is_nak);
	udp_sendto(upcb, pp, &dest_addr, port);
	pbuf_free(pp);
}

static void handle_request(struct udp_pcb *upcb, struct netif *netif, u16_t port)
{
	const int options_size = sizeof(dhcp_data.dp_options);
	ip4_addr_t own = *netif_ip4_addr(netif);
	ip4_addr_t requested;
	dhcp_entry_t *entry;
	dhcp_entry_t *previous;
	uint8_t *ptr;
	bool for_us = false;

	/* The client names the server it has chosen when it answers an offer */
	ptr = find_dhcp_option(dhcp_data.dp_options, options_size, DHCP_SERVERID);
	if (ptr != NULL)
	{
		if (ptr[1] != 4 || get_ip(ptr + 2).addr != own.addr) return;
		for_us = true;
	}

	/* A renewing client has no requested address option and puts its address in ciaddr */
	ptr = find_dhcp_option(dhcp_data.dp_options, options_size, DHCP_IPADDRESS);
	if (ptr != NULL)
	{
		if (ptr[1] != 4) return;
		requested = get_ip(ptr + 2);
	}
	else
	{
		requested = get_ip(dhcp_data.dp_ciaddr);
	}
	if (requested.addr == 0) return;

	entry = entry_by_ip(requested);
	if (entry == NULL || (!is_vacant(entry) && memcmp(entry->mac, dhcp_data.dp_chaddr, 6) != 0))
	{
		/* Tell the client to start over instead of letting it time out. Stay silent about
		   addresses of other networks, which another server may have handed out. */
		if (for_us || ip4_addr_netcmp(&requested, &own, netif_ip4_netmask(netif)))
			send_reply(upcb, netif, DHCP_NAK, NULL, port);
		return;
	}

	previous = entry_by_mac(dhcp_data.dp_chaddr);
	if (previous != NULL && previous != entry) free_entry(previous);
	memcpy(entry->mac, dhcp_data.dp_chaddr, 6);
	send_reply(upcb, netif, DHCP_ACK, entry, port);
}

static void udp_recv_proc(void *arg, struct udp_pcb *upcb, struct pbuf *p, const ip_addr_t *addr, u16_t port)
{
	static const uint8_t no_mac[6];
	uint8_t *ptr;
	dhcp_entry_t *entry;
	struct netif *netif = netif_get_by_index(p->if_idx);
	unsigned n;

	(void)arg;
	(void)addr;

	/* Clear first, so that a short packet is not completed with parts of the previous one */
	memset(&dhcp_data, 0, sizeof(dhcp_data));
	n = pbuf_copy_partial(p, &dhcp_data, sizeof(dhcp_data), 0);
	pbuf_free(p);

	/* An all-zero address marks free entries */
	if (netif == NULL || n <= offsetof(DHCP_TYPE, dp_options) || dhcp_data.dp_op != 1 ||
		memcmp(dhcp_data.dp_chaddr, no_mac, 6) == 0) return;

	ptr = find_dhcp_option(dhcp_data.dp_options, sizeof(dhcp_data.dp_options), DHCP_MESSAGETYPE);
	if (ptr == NULL || ptr[1] != 1) return;

	switch (ptr[2])
	{
		case DHCP_DISCOVER:
			entry = entry_by_mac(dhcp_data.dp_chaddr);
			if (entry == NULL) entry = vacant_address();
			if (entry == NULL) entry = recycle_address();
			if (entry == NULL) break;
			send_reply(upcb, netif, DHCP_OFFER, entry, port);
			break;

		case DHCP_REQUEST:
			handle_request(upcb, netif, port);
			break;

		case DHCP_RELEASE:
			entry = entry_by_mac(dhcp_data.dp_chaddr);
			if (entry != NULL) free_entry(entry);
			break;

		default:
			break;
	}
}

err_t dhserv_init(const dhcp_config_t *c)
{
	err_t err;
	udp_init();
	dhserv_free();
	pcb = udp_new();
	if (pcb == NULL)
		return ERR_MEM;
	err = udp_bind(pcb, IP_ADDR_ANY, c->port);
	if (err != ERR_OK)
	{
		dhserv_free();
		return err;
	}
	udp_recv(pcb, udp_recv_proc, NULL);
	config = c;
	return ERR_OK;
}

void dhserv_free(void)
{
	if (pcb == NULL) return;
	udp_remove(pcb);
	pcb = NULL;
}
