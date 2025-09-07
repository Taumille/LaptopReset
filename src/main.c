#include "zephyr/kernel_structs.h"
#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/printk.h>
#include <zephyr/device.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/linker/sections.h>
#include <stdio.h>

#include <zephyr/net/net_if.h>
#include <zephyr/net/net_core.h>
#include <zephyr/net/net_context.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/random/random.h>

#include <zephyr/kernel.h>
#include <zephyr/net/icmp.h>
#include <zephyr/net/net_pkt.h>

#define DHCP_OPTION_NTP (42)

static uint8_t ntp_server[4];

static struct net_mgmt_event_callback mgmt_cb;

static struct net_dhcpv4_option_callback dhcp_cb;

static void start_dhcpv4_client(struct net_if *iface, void *user_data)
{
	ARG_UNUSED(user_data);

	printk("Start on %s: index=%d\n", net_if_get_device(iface)->name,
		net_if_get_by_iface(iface));
	net_dhcpv4_start(iface);
}

static void handler(struct net_mgmt_event_callback *cb,
		    uint64_t mgmt_event,
		    struct net_if *iface)
{
	int i = 0;

	if (mgmt_event != NET_EVENT_IPV4_ADDR_ADD) {
		return;
	}

	for (i = 0; i < NET_IF_MAX_IPV4_ADDR; i++) {
		char buf[NET_IPV4_ADDR_LEN];

		if (iface->config.ip.ipv4->unicast[i].ipv4.addr_type !=
							NET_ADDR_DHCP) {
			continue;
		}

		printk("   Address[%d]: %s\n", net_if_get_by_iface(iface),
			net_addr_ntop(AF_INET,
			    &iface->config.ip.ipv4->unicast[i].ipv4.address.in_addr,
						  buf, sizeof(buf)));
		printk("    Subnet[%d]: %s\n", net_if_get_by_iface(iface),
			net_addr_ntop(AF_INET,
				       &iface->config.ip.ipv4->unicast[i].netmask,
				       buf, sizeof(buf)));
		printk("    Router[%d]: %s\n", net_if_get_by_iface(iface),
			net_addr_ntop(AF_INET,
						 &iface->config.ip.ipv4->gw,
						 buf, sizeof(buf)));
		printk("Lease time[%d]: %u seconds\n", net_if_get_by_iface(iface),
			iface->config.dhcpv4.lease_time);
	}
}

static void option_handler(struct net_dhcpv4_option_callback *cb,
			   size_t length,
			   enum net_dhcpv4_msg_type msg_type,
			   struct net_if *iface)
{
	char buf[NET_IPV4_ADDR_LEN];

	printk("DHCP Option %d: %s\n", cb->option,
		net_addr_ntop(AF_INET, cb->data, buf, sizeof(buf)));
}

static const struct pwm_dt_spec servo = PWM_DT_SPEC_GET(DT_NODELABEL(servo));
static const uint32_t min_pulse = DT_PROP(DT_NODELABEL(servo), min_pulse);
static const uint32_t max_pulse = DT_PROP(DT_NODELABEL(servo), max_pulse);

#define STEP PWM_USEC(100)

enum direction {
	DOWN,
	UP,
};

// Global context for ping
static struct {
    struct net_icmp_ctx icmp;
    struct sockaddr_in addr;
    struct net_if *iface;
    bool received_reply;
} ping_ctx;

// Callback to handle ICMP echo replies
static int handle_echo_reply(struct net_icmp_ctx *ctx, struct net_pkt *pkt,
                             struct net_icmp_ip_hdr *hdr, struct net_icmp_hdr *icmp_hdr,
                             void *user_data) {
    ARG_UNUSED(ctx);
    ARG_UNUSED(icmp_hdr);
    ARG_UNUSED(user_data);

    // Mark that a reply was received
    ping_ctx.received_reply = true;
    return 0;
}

// Function to check if the host is reachable
bool network_check(const char *host_ip) {
    int ret;
    struct net_icmp_ping_params params = {
        .identifier = sys_rand32_get(),
        .sequence = 1,
        .tc_tos = 0,
        .priority = -1,
        .data = NULL,
        .data_size = 0,
    };

    // Initialize the ICMP context
    ret = net_icmp_init_ctx(&ping_ctx.icmp, NET_ICMPV4_ECHO_REPLY, 0, handle_echo_reply);
    if (ret < 0) {
        printk("Failed to initialize ICMP context: %d\n", ret);
        return false;
    }

    // Set up the target address
    ret = net_addr_pton(AF_INET, host_ip, &ping_ctx.addr.sin_addr);
    if (ret != 0) {
        printk("Invalid IP address: %s", host_ip);
        net_icmp_cleanup_ctx(&ping_ctx.icmp);
        return false;
    }
    ping_ctx.addr.sin_family = AF_INET;

    // Select the network interface (use default iface)
    ping_ctx.iface = net_if_get_default();
    if (!ping_ctx.iface) {
        printk("No network interface found");
        net_icmp_cleanup_ctx(&ping_ctx.icmp);
        return false;
    }

    // Reset the reply flag
    ping_ctx.received_reply = false;

    // Send the ICMP echo request
    ret = net_icmp_send_echo_request(&ping_ctx.icmp, ping_ctx.iface, (struct sockaddr *)&ping_ctx.addr, &params, NULL);
    if (ret < 0) {
        printk("Failed to send ICMP echo request: %d", ret);
        net_icmp_cleanup_ctx(&ping_ctx.icmp);
        return false;
    }

    // Wait for a reply (or timeout)
    k_sleep(K_SECONDS(2));

    // Clean up
    net_icmp_cleanup_ctx(&ping_ctx.icmp);

    // Return true if a reply was received
    return ping_ctx.received_reply;
}

int press_button(){
    pwm_set_pulse_dt(&servo, min_pulse);
    k_sleep(K_SECONDS(1));
    pwm_set_pulse_dt(&servo, max_pulse);
}

int main(void)
{
	printk("Servomotor control\n");

    /* Setup PWM for servo */
	if (!pwm_is_ready_dt(&servo)) {
		printk("Error: PWM device %s is not ready\n", servo.dev->name);
		return 0;
	}
    pwm_set_pulse_dt(&servo, max_pulse);

	printk("Run dhcpv4 client\n");

	net_mgmt_init_event_callback(&mgmt_cb, handler,
				     NET_EVENT_IPV4_ADDR_ADD);
	net_mgmt_add_event_callback(&mgmt_cb);

	net_dhcpv4_init_option_callback(&dhcp_cb, option_handler,
					DHCP_OPTION_NTP, ntp_server,
					sizeof(ntp_server));

	net_dhcpv4_add_option_callback(&dhcp_cb);

	net_if_foreach(start_dhcpv4_client, NULL);

    k_sleep(K_SECONDS(20));
	while (1) {
        printk("Pinging interface...\n");
        if(network_check("192.168.1.13")){
            printk("Success !\n");
        }
        else {
            printk("Fail ! Rebooting...\n");
            press_button();
        }
        k_sleep(K_SECONDS(60));
	}
	return 0;
}
