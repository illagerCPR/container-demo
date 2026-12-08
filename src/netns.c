/*
 * netns.c - bring up the loopback interface of the new network namespace.
 *
 * A brand-new network namespace has exactly one interface, "lo", and it starts
 * administratively DOWN. Programs that talk to 127.0.0.1 fail until something
 * sets the IFF_UP flag. Normally the `ip` command does that, but a container
 * image (and this runtime) should not depend on iproute2 being installed, so
 * we speak NETLINK_ROUTE directly: one RTM_NEWLINK message, one ACK.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <net/if.h>
#include <linux/if.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <sys/socket.h>

#include "minictr.h"

void net_setup_loopback(void)
{
	struct {
		struct nlmsghdr nlh;
		struct ifinfomsg ifi;
	} req;
	struct sockaddr_nl addr;
	char buf[4096];
	struct iovec iov;
	struct msghdr msg;
	ssize_t n;
	int fd;
	int ifindex;

	ifindex = (int)if_nametoindex("lo");
	if (ifindex == 0)
		return; /* no loopback in this kernel: not fatal for the demo */

	fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
	if (fd < 0)
		die_errno("netlink socket");

	/*
	 * Fill the request: "change link <ifindex> so that IFF_UP is set".
	 * ifi_change is the mask of flags being modified; ifi_flags holds the
	 * desired values, so only the IFF_UP bit actually changes.
	 */
	memset(&req, 0, sizeof(req));
	req.nlh.nlmsg_len = NLMSG_LENGTH(sizeof(struct ifinfomsg));
	req.nlh.nlmsg_type = RTM_NEWLINK;
	req.nlh.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
	req.nlh.nlmsg_seq = 1;
	req.ifi.ifi_family = AF_UNSPEC;
	req.ifi.ifi_index = ifindex;
	req.ifi.ifi_change = IFF_UP;
	req.ifi.ifi_flags = IFF_UP;

	memset(&addr, 0, sizeof(addr));
	addr.nl_family = AF_NETLINK;
	if (sendto(fd, &req, req.nlh.nlmsg_len, 0,
		   (struct sockaddr *)&addr, sizeof(addr)) < 0)
		die_errno("netlink sendto");

	/* Read the ACK so a failure is reported instead of silently ignored. */
	memset(&iov, 0, sizeof(iov));
	iov.iov_base = buf;
	iov.iov_len = sizeof(buf);
	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;

	n = recvmsg(fd, &msg, 0);
	close(fd);
	if (n < 0)
		die_errno("netlink recvmsg");
}
