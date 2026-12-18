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
# densaugeo/base64 1.4.0 (MIT, one header), which MeshCore's companion_radio includes.
MESHCORE_SDR_BASE64_VERSION = 574949c67f25d500c204ffc12ab80d576d5bd6f2
MESHCORE_SDR_BASE64_TARBALL = base64_arduino-$(MESHCORE_SDR_BASE64_VERSION).tar.gz
MESHCORE_SDR_EXTRA_DOWNLOADS = \
	https://github.com/rweather/arduinolibs/archive/$(MESHCORE_SDR_CRYPTO_VERSION)/$(MESHCORE_SDR_CRYPTO_TARBALL) \
	https://github.com/densaugeo/base64_arduino/archive/$(MESHCORE_SDR_BASE64_VERSION)/$(MESHCORE_SDR_BASE64_TARBALL)

MESHCORE_SDR_DEPENDENCIES = libiio libad9361-iio mosquitto
MESHCORE_SDR_SUBDIR = sdr
MESHCORE_SDR_CONF_OPTS = \
	-DMESHCORE_DIR=$(@D) \
	-DCRYPTO_DIR=$(@D)/third_party/arduinolibs/libraries/Crypto \
	-DBASE64_DIR=$(@D)/third_party/base64/src \
	-DMESHCORE_SDR_MQTT=ON

define MESHCORE_SDR_ADD_PORT
	mkdir -p $(@D)/sdr $(@D)/third_party/arduinolibs $(@D)/third_party/base64
	rsync -a $(BR2_EXTERNAL_PLUTOSDR_PATH)/app/meshcore-sdr/ $(@D)/sdr/
	tar -xzf $(MESHCORE_SDR_DL_DIR)/$(MESHCORE_SDR_CRYPTO_TARBALL) \
		-C $(@D)/third_party/arduinolibs --strip-components=1
	tar -xzf $(MESHCORE_SDR_DL_DIR)/$(MESHCORE_SDR_BASE64_TARBALL) \
		-C $(@D)/third_party/base64 --strip-components=1
endef
MESHCORE_SDR_POST_EXTRACT_HOOKS += MESHCORE_SDR_ADD_PORT

# The modem service and the MeshCore apps on it (S62meshcore), and ltecal (LTE frequency
# calibration for Tezuka's Calibrate page). The CMake project also builds test tools and the
# stand-alone repeater (meshcore-sdr-repeater-direct), which stay off the device.
MESHCORE_SDR_PROGRAMS = modem repeater companion room
define MESHCORE_SDR_INSTALL_TARGET_CMDS
	$(foreach p,$(MESHCORE_SDR_PROGRAMS),\
		$(INSTALL) -D -m 0755 $(@D)/sdr/meshcore-sdr-$(p) $(TARGET_DIR)/usr/bin/meshcore-sdr-$(p)$(sep))
	$(INSTALL) -D -m 0755 $(@D)/sdr/ltecal $(TARGET_DIR)/usr/bin/ltecal
	# The Observer app is the repeater program (run with --observer), under its own name for
	# pidof/killall. A hard link: with a symlink, busybox pidof matches /proc/PID/exe, the repeater.
	ln -f $(TARGET_DIR)/usr/bin/meshcore-sdr-repeater $(TARGET_DIR)/usr/bin/meshcore-sdr-observer
endef

define MESHCORE_SDR_INSTALL_INIT_SYSV
	$(INSTALL) -D -m 0755 $(MESHCORE_SDR_PKGDIR)/S62meshcore \
		$(TARGET_DIR)/etc/init.d/S62meshcore
endef

$(eval $(cmake-package))
