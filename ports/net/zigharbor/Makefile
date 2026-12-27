PORTNAME=	zigharbor
DISTVERSIONPREFIX=	v
DISTVERSION=	0.1.0
CATEGORIES=	net

MAINTAINER=	ports@FreeBSD.org
COMMENT=	Local Zigbee coordinator with MQTT, REST and MCP
WWW=		https://github.com/${GH_ACCOUNT}/${GH_PROJECT}

LIB_DEPENDS=	libmicrohttpd.so:www/libmicrohttpd \
		libmosquitto.so:net/mosquitto

USES=		gmake pkgconfig
USE_GITHUB=	yes
GH_PROJECT?=	zigharbor

.if !defined(GH_ACCOUNT) || empty(GH_ACCOUNT)
IGNORE=		requires GH_ACCOUNT for the published ZigHarbor GitHub repository
.endif

.include <bsd.port.mk>
