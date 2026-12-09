################################################################################
#
# tr-afe
#
################################################################################

TR_AFE_VERSION = 1.0.0
TR_AFE_SITE = $(TOPDIR)/package/thirdreality/tr-afe
TR_AFE_SITE_METHOD = local
TR_AFE_LICENSE = Apache-2.0
TR_AFE_INSTALL_STAGING = YES
TR_AFE_INSTALL_TARGET = NO
TR_AFE_DEPENDENCIES = host-pkgconf webrtc-audio-processing

$(eval $(cmake-package))
