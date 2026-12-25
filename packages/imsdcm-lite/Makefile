# SPDX-License-Identifier: GPL-2.0-only
#
# imsdcm-lite: lightweight C AP-side IMS data connection service (QMI 770 over
# QRTR) + early WDS IMS profile provisioning (IMCN=1 + PCSCF-via-PCO=1) for
# MSM8916 boards that need 4G-only IMS / SMS-over-IMS without Python or audio.

include $(TOPDIR)/rules.mk

PKG_NAME:=imsdcm-lite
PKG_VERSION:=1.0
PKG_RELEASE:=1

PKG_LICENSE:=GPL-2.0-only
PKG_MAINTAINER:=OpenWrt Community

include $(INCLUDE_DIR)/package.mk

define Package/imsdcm-lite
  SECTION:=net
  CATEGORY:=Network
  SUBMENU:=Telephony
  TITLE:=Lightweight C IMS data connection daemon (QMI 770) for MSM8916
  DEPENDS:=@TARGET_msm89xx +qmi-utils +qmi-raw +modemmanager +qrtr-utils
endef

define Package/imsdcm-lite/description
 Lightweight zero-Python AP-side IMS data connection service (QMI service 770
 over QRTR) plus early WDS "ims" profile provisioning (IMCN=1 + PCSCF-via-PCO=1)
 and ModemManager disconnect guard for SMS over IMS / VoLTE on MSM8916 modems.
endef

TARGET_CFLAGS += -Wall -Wextra

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(TARGET_CC) $(TARGET_CPPFLAGS) $(TARGET_CFLAGS) \
		-o $(PKG_BUILD_DIR)/imsdcm $(PKG_BUILD_DIR)/imsdcm.c \
		$(TARGET_LDFLAGS)
endef

define Package/imsdcm-lite/install
	$(INSTALL_DIR) $(1)/usr/sbin $(1)/etc/init.d $(1)/etc/rc.d \
		$(1)/etc/hotplug.d/wwan $(1)/etc/ModemManager/connection.d
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/imsdcm $(1)/usr/sbin/imsdcm
	$(INSTALL_BIN) ./files/ims-profile-setup $(1)/usr/sbin/ims-profile-setup
	$(INSTALL_BIN) ./files/ims-profile-watch $(1)/usr/sbin/ims-profile-watch
	$(INSTALL_BIN) ./files/imsdcm.init $(1)/etc/init.d/imsdcm
	$(INSTALL_BIN) ./files/ims-profile.init $(1)/etc/init.d/ims-profile
	$(INSTALL_BIN) ./files/ims-profile-watch.init $(1)/etc/init.d/ims-profile-watch
	$(LN) ../init.d/imsdcm $(1)/etc/rc.d/S61imsdcm
	$(LN) ../init.d/ims-profile $(1)/etc/rc.d/S94ims-profile
	$(LN) ../init.d/ims-profile-watch $(1)/etc/rc.d/S97ims-profile-watch
	$(INSTALL_BIN) ./files/20-ims-profile $(1)/etc/hotplug.d/wwan/20-ims-profile
	$(INSTALL_BIN) ./files/10-report-down $(1)/etc/ModemManager/connection.d/10-report-down
endef

$(eval $(call BuildPackage,imsdcm-lite))
