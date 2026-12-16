################################################################################
#
# MESHCORE_SDR
#
################################################################################

# Main source: MeshCore itself, pinned to the commit tested on air, compiled
# unmodified. The SDR port (app/meshcore-sdr) and the rweather Crypto library
# MeshCore depends on are added next to it by the post-extract hook.
MESHCORE_SDR_VERSION = 0ec908371c9e3e6c9244edff323990cfcf794a88
MESHCORE_SDR_SITE = $(call github,meshcore-dev,MeshCore,$(MESHCORE_SDR_VERSION))
MESHCORE_SDR_LICENSE = MIT
MESHCORE_SDR_LICENSE_FILES = license.txt

MESHCORE_SDR_CRYPTO_VERSION = 37a76b8f7516568e1c575b6dc9268da1ccaac6b6
MESHCORE_SDR_CRYPTO_TARBALL = arduinolibs-$(MESHCORE_SDR_CRYPTO_VERSION).tar.gz
MESHCORE_SDR_EXTRA_DOWNLOADS = \
	https://github.com/rweather/arduinolibs/archive/$(MESHCORE_SDR_CRYPTO_VERSION)/$(MESHCORE_SDR_CRYPTO_TARBALL)

MESHCORE_SDR_DEPENDENCIES = libiio libad9361-iio mosquitto
MESHCORE_SDR_SUBDIR = sdr
MESHCORE_SDR_CONF_OPTS = \
	-DMESHCORE_DIR=$(@D) \
	-DCRYPTO_DIR=$(@D)/third_party/arduinolibs/libraries/Crypto \
	-DMESHCORE_SDR_MQTT=ON

define MESHCORE_SDR_ADD_PORT
	mkdir -p $(@D)/sdr $(@D)/third_party/arduinolibs
	rsync -a $(BR2_EXTERNAL_PLUTOSDR_PATH)/app/meshcore-sdr/ $(@D)/sdr/
	tar -xzf $(MESHCORE_SDR_DL_DIR)/$(MESHCORE_SDR_CRYPTO_TARBALL) \
		-C $(@D)/third_party/arduinolibs --strip-components=1
endef
MESHCORE_SDR_POST_EXTRACT_HOOKS += MESHCORE_SDR_ADD_PORT

# The repeater, and ltecal (LTE frequency calibration for Tezuka's Calibrate page). The
# CMake project also builds test tools that stay off the device.
define MESHCORE_SDR_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/sdr/meshcore-sdr-repeater \
		$(TARGET_DIR)/usr/bin/meshcore-sdr-repeater
	$(INSTALL) -D -m 0755 $(@D)/sdr/ltecal $(TARGET_DIR)/usr/bin/ltecal
endef

define MESHCORE_SDR_INSTALL_INIT_SYSV
	$(INSTALL) -D -m 0755 $(MESHCORE_SDR_PKGDIR)/S62meshcore \
		$(TARGET_DIR)/etc/init.d/S62meshcore
endef

$(eval $(cmake-package))
