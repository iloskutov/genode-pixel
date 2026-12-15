#
# The phone's sensor stack, shared by the scenarios with sensors
#
# The sensors of the phone hang off the AoC, whose firmware runs their
# drivers and the sensor fusion. The phone's unmodified sensor multi-HAL
# runs under 'android_loader' as 'sensors_hal' and loads the sub-HAL
# 'sensors.usf.so', which talks to the AoC through Google's libusf over the
# channel nodes acd-com.google.usf[.non_wake_up] of 'pixel_aoc'. The
# multi-HAL asks the sub-HAL for its sensors at start, before any client
# connects: the sub-HAL then reads the sensor list from the AoC.
#
# libusf selects its sensor registry by the board revision, which the boot
# loader of the phone writes into the device tree: the stack provides the
# values of this phone as files. It pairs the clocks of the AoC and of the
# AP by the sysfs attribute "aoc_clock_and_kernel_boottime" of 'pixel_aoc'.
# There is no CHRE daemon: the sub-HAL's CHRE client connects to
# /dev/socket/chre, a silent socket of 'android_loader', and waits there
# instead of retrying every 4 s.
#
# 'sensor_manager' is the HAL's client and serves Android's ISensorManager,
# once the HAL is up, to the phone's daemons: it passes the events of the
# sensors a client enabled to the client's event queues. It also keeps the
# accelerometer active and reports its latest value as channel 'motion'.
#
# The files of the phone are not part of Genode.
# 'tool/collect_vendor_files sensors' copies them from the product
# directory of the phone's LineageOS build into
# 'contrib/pixel_sensors_vendor.tar'. The AoC firmware comes from the
# archive AUDIO_FW, as for 'aoc_pixel'. AOC_LOG=yes enables the log of the
# AoC firmware.
#
# 'android_loader', 'android_prop', 'android_binder' and 'sensor_manager'
# come from the depot of this tree at the versions of
# 'sensor_stack_archives' (README of 'goa-packages').
#

proc sensor_stack_targets { } {
	return {
		server/report_rom
		driver/platform/gs201
		driver/aoc/pixel
		lib/vfs lib/vfs_import lib/vfs_jitterentropy
		lib/libc lib/libm lib/posix lib/stdcxx
	}
}


proc sensor_stack_archives { } {
	return {
		iloskutov_pixel7/src/android_loader/2026-11-14
		iloskutov_pixel7/src/android_prop/2026-11-07
		iloskutov_pixel7/src/android_binder/2026-11-07
		iloskutov_pixel7/src/sensor_manager/2026-12-15
	}
}


#
# The AoC firmware and the driver's settings and policy, the files of the
# phone as tar archive 'sensors.tar', the multi-HAL's config, the board
# revision
#
proc sensor_stack_files { } {

	set aoc_log no
	if {[info exists ::env(AOC_LOG)]} { set aoc_log $::env(AOC_LOG) }

	set audio_fw [file join [genode_dir] contrib pixel_audio_firmware.tar]
	if {[info exists ::env(AUDIO_FW)]} {
		set audio_fw [file normalize $::env(AUDIO_FW)] }

	set vendor_tar [genode_dir]/contrib/pixel_sensors_vendor.tar

	foreach f [list $audio_fw $vendor_tar] {
		if {![file isfile $f]} {
			puts stderr "Error: $f missing, see sensor_stack.inc"
			exit 1
		}
	}

	exec tar xf $audio_fw -C [run_dir]/genode aoc.bin
	exec cp $vendor_tar [run_dir]/genode/sensors.tar

	# the exact size of the firmware image: a ROM dataspace is page-rounded
	set fd [open [run_dir]/genode/aoc_settings w]
	puts $fd "settings | aoc_log: $aoc_log
+ firmware aoc.bin | size: [file size [run_dir]/genode/aoc.bin]
-"
	close $fd

	set fd [open [run_dir]/genode/aoc_config w]
	puts $fd {config
+ policy | label_prefix: sensors_hal
  + node | prefix: acd-com.google.usf
  + node | prefix: aoc_clock_and_kernel_boottime
-}
	close $fd

	#
	# The sub-HAL of the sensors on the AoC only, in place of the phone's
	# hals.conf, which also names the HAL of dynamic sensors (uhid)
	#
	set fd [open [run_dir]/genode/hals.conf w]
	puts $fd "sensors.usf.so"
	close $fd

	#
	# The board revision, which the boot loader writes into the device tree
	# (chosen/plat: big-endian cells, chosen/config/pcbcfg: a string) and
	# libusf takes to select the sensor registry. The values are those of
	# this phone under its Android (a Pixel 7 of stage MP 1.0).
	#
	foreach {name value} {product 4 stage 6 major 1 minor 0 variant 0} {
		set fd [open [run_dir]/genode/dt_plat_$name w]
		fconfigure $fd -translation binary
		puts -nonewline $fd [binary format I $value]
		close $fd
	}
	set fd [open [run_dir]/genode/dt_pcbcfg w]
	fconfigure $fd -translation binary
	puts -nonewline $fd "G650-07896-06\0"
	close $fd
}


#
# The policy of 'pixel_aoc' in the config of the platform driver
#
proc sensor_stack_platform_policy { } {
	return {    + policy | label_prefix: pixel_aoc | info: yes
      + device gsa
      + device s2mpu_gsa
      + device aoc
      + device aoc_mbox0
      + device aoc_mbox1
      + device aoc_mbox2}
}


#
# The properties and the policy of 'sensors_hal' in the config of
# 'android_prop'
#
proc sensor_stack_prop_config { } {
	return {    + property | name: ro.boot.hardware.revision | value: MP1.0
    + property | name: ro.revision               | value: MP1.0
    + policy | label_prefix: sensors_hal
      + allow | prefix:}
}


#
# 'pixel_aoc', 'sensors_hal' and 'sensor_manager', which reports to
# 'report_child'
#
proc sensor_stack_start_nodes { report_child } {
	return [string cat {
+ start pixel_aoc | caps: 600 | ram: 96M | managing_system: yes
  . managing_system: SMCs to Trusty through core's system control. No
  . affinity: a standard call and its restart must reach Trusty from the
  . same CPU.
  + provides
    + service Aoc
    + service Android_chardev
  + route
    + service ROM | label: dtb      | + parent | label: pixel_aoc-google_pixel7.dtb
    + service ROM | label: settings | + parent | label: aoc_settings
    + service ROM | label: config   | + parent | label: aoc_config
    + service Platform | + child platform
    + service Dma      | + child platform
    + service Timer    | + child timer
    + any-service      | + parent

+ start sensors_hal | caps: 600 | ram: 256M
  . the binder services the sub-HAL looks up exist nowhere: answered at
  . once as not declared instead of waited for
  + binary android_loader
  + provides | + service Android_binder
  + config | program: /vendor/bin/hw/android.hardware.sensors-service.multihal
    + arg | value: /vendor/bin/hw/android.hardware.sensors-service.multihal
    + env | value: ANDROID_ROOT=/system
    + property_service
    + export_binder
    + chardev | prefix: /dev/acd-
    + chardev | prefix: /sys/devices/platform/19000000.aoc/aoc_clock_and_kernel_boottime
    + silent_socket | path: /dev/socket/chre
    + undeclared_service | name: android.frameworks.stats.IStats/default
    + undeclared_service | name: android.system.suspend.ISystemSuspend/default
    + undeclared_service | name: android.hardware.contexthub.IContextHub/default
    + undeclared_service | name: com.google.hardware.pixel.display.IDisplay/default
    + undeclared_service | name: vendor.google.whitechapel.audio.extension.IAudioExtension/default
    + vfs
      + dir vendor | + dir etc | + dir sensors | + rom hals.conf
      + tar sensors.tar
      + dir data   | + ram
      + dir mnt    | + ram
      + dir sys
        + ram
        + dir firmware
          + dir devicetree
            + dir base
              + dir chosen
                + dir plat
                  + rom product | label: dt_plat_product
                  + rom stage   | label: dt_plat_stage
                  + rom major   | label: dt_plat_major
                  + rom minor   | label: dt_plat_minor
                  + rom variant | label: dt_plat_variant
                + dir config | + rom pcbcfg | label: dt_pcbcfg
      + dir dev
        + log
        + jitterentropy random
        + rtc
    + libc | stdout: /dev/log | stderr: /dev/log | rng: /dev/random | rtc: /dev/rtc | cwd: /
  + route
    + service Android_chardev  | + child pixel_aoc
    + service Android_property | + child android_prop
    + service Timer            | + child timer
    + service Rtc              | + child platform
    + any-service              | + parent

+ start sensor_manager | caps: 200 | ram: 8M
  + provides | + service Android_binder
  + config
    + sensor_hal
    + vfs
    + libc
  + route
    + service Android_binder | + child sensors_hal
    + service Timer          | + child timer
    + service Report         | + child } $report_child {
    + any-service            | + parent
}]
}
