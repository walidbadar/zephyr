.. zephyr:code-sample:: fpga-mgmt
   :name: FPGA bitstream management
   :relevant-api: fpga_mgmt fpga_interface

   Load an FPGA bitstream from storage at boot.

Overview
********

This sample enables the FPGA bitstream management subsystem with
:kconfig:option:`CONFIG_FPGA_MGMT_LOAD_ON_BOOT`. During system initialization the subsystem reads
the bitstream from one of its storage backends and passes it to the device of the ``zephyr,fpga``
chosen node with :c:func:`fpga_load`, streamed through two buffers of
:kconfig:option:`CONFIG_FPGA_LOAD_STREAM_SIZE` bytes, the next one read while the driver takes the
current one. The application itself does nothing; ``main()`` is empty, and it starts once the load
has finished or failed.

With the flash partition backend, the bitstream is the MCUboot image in the partition of the
``zephyr,fpga-bitstream-partition`` chosen node, whose header and SHA-256 hash are checked. With
the file system backend, :kconfig:option:`CONFIG_FPGA_MGMT_LOAD_ON_BOOT_FS` loads the file
:kconfig:option:`CONFIG_FPGA_MGMT_BACKEND_FS_BOOT_FILE` as it is.

If the storage holds no valid bitstream, an error is logged and the system keeps running.

Requirements
************

On :zephyr:board:`native_sim` the sample uses the flash partition backend. Its overlay points
``zephyr,fpga`` at a :dtcompatible:`zephyr,fake-fpga` device, which accepts any bitstream and logs
its size and CRC-32, and ``zephyr,fpga-bitstream-partition`` at ``slot1_partition`` of the flash
simulator.

On the :zephyr:board:`intel_socfpga_agilex5_socdk` the board devicetree points ``zephyr,fpga`` at
the Agilex FPGA device and ``zephyr,fpga-bitstream-partition`` at ``fpga_slot0_partition``, which is
at offset ``0x04400000`` of the QSPI flash and 8 MiB long. The bitstream image has to be in the QSPI
flash at that offset; the Quartus Programming File Generator can place it there as a raw file of the
``.jic``. The configuration enables the SiP SVC service the FPGA driver reaches the Secure Device
Manager through.

On another board, add an overlay that points the two chosen nodes at the FPGA device and at the
bitstream partition. The FPGA driver must accept a streamed bitstream
(:kconfig:option:`CONFIG_FPGA_LOAD_STREAM`).

Building and Running
********************

Wrap the bitstream in an MCUboot image with ``imgtool`` from the MCUboot repository, with the size
of the partition as the slot size, ``0x800000`` on the Agilex 5 SoC development kit:

.. code-block:: console

   imgtool sign --header-size 32 --pad-header --align 4 --version 1.0.0 \
           --slot-size 0x800000 design.core.rbf bitstream.img

``imgtool`` puts a 32-byte header in front of the unchanged bitstream and a TLV area with the image
hash behind it.

Agilex 5 SoC development kit
============================

Program ``bitstream.img`` into the QSPI flash at offset ``0x04400000``, then build and run:

.. zephyr-app-commands::
   :zephyr-app: samples/subsys/mgmt/fpga_mgmt
   :board: intel_socfpga_agilex5_socdk
   :goals: build

native_sim
==========

.. zephyr-app-commands::
   :zephyr-app: samples/subsys/mgmt/fpga_mgmt
   :board: native_sim/native/64
   :goals: build

Sign the bitstream with ``--slot-size 0x69000``, the size of ``slot1_partition``, write the image at
the offset of that partition into the flash simulator file and start the sample with it:

.. code-block:: console

   python3 -c "f = bytearray(b'\xff' * 0x100000); img = open('bitstream.img', 'rb').read(); \
           f[0x75000:0x75000 + len(img)] = img; open('flash.bin', 'wb').write(f)"
   ./build/zephyr/zephyr.exe --flash=flash.bin

Sample Output
=============

.. code-block:: console

   <inf> fpga_mgmt: fake-fpga: loading 100000 bytes
   <inf> fpga_fake: fake-fpga: 100000 bytes, CRC-32 0x446a44fa
   <inf> fpga_mgmt: fake-fpga configured at boot

With no image in the partition:

.. code-block:: console

   <err> fpga_mgmt: Bad magic or sizes
   <err> fpga_mgmt: Flash area 2: invalid FPGA image (-8)
   <err> fpga_mgmt: fake-fpga: no bitstream loaded at boot (-8)
