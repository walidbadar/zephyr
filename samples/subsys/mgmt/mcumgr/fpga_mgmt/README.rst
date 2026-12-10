.. zephyr:code-sample:: fpga-mgmt
   :name: FPGA management over MCUmgr
   :relevant-api: fpga_mgr mcumgr_fpga_mgmt fpga_interface

   Upload FPGA images to FPGA slots, load them into the FPGA and load one at boot.

Overview
********

This sample enables the MCUmgr :ref:`FPGA management group <mcumgr_smp_group_62>`
(:kconfig:option:`CONFIG_MCUMGR_GRP_FPGA`) and the load at boot of the FPGA bitstream management
subsystem (:kconfig:option:`CONFIG_FPGA_MGR_LOAD_ON_BOOT`). The application has no code of its
own.

The FPGA slots are the flash partitions with the node labels ``fpga_slot0_partition`` to
``fpga_slot3_partition``. An FPGA image is an MCUboot image written by ``imgtool`` with the
bitstream as its payload. It is not signed with a key; its SHA-256 hash is checked after an
upload and before a load.

No MCUmgr client supports the FPGA management group, so the sample comes with a client,
``fpga_mgmt_client.py``, for the SMP serial transport. It needs the ``cbor2`` and ``pyserial``
Python packages.

Requirements
************

On :zephyr:board:`native_sim` the sample uses the fake FPGA driver, two FPGA slots of 256 KiB in
the simulated flash and a second UART for SMP. The slot loaded at boot is stored in the settings
(:kconfig:option:`CONFIG_FPGA_MGR_LOADER_IMG_BOOT_SLOT`).

On the Agilex 5 SoC development kit the FPGA slots are two partitions of the QSPI flash, an FPGA
image holds the core bitstream of the design, and SMP shares the console UART with the shell.

Another board needs an overlay with the ``zephyr,fpga`` and ``zephyr,fpga-bitstream-partition``
chosen nodes and the FPGA slots, and an MCUmgr transport in its configuration file.

Building and Running
********************

.. zephyr-app-commands::
   :zephyr-app: samples/subsys/mgmt/mcumgr/fpga_mgmt
   :board: native_sim
   :goals: build

Run the application with a file for the simulated flash, so that the FPGA slots keep their images
between runs. The second pseudoterminal it prints is the SMP transport:

.. code-block:: console

   $ ./build/zephyr/zephyr.exe -flash=flash.bin
   uart connected to pseudotty: /dev/pts/9
   uart_1 connected to pseudotty: /dev/pts/10
   <err> fpga_mgr: Flash area 5: invalid FPGA image (-8)
   <err> fpga_mgr: fake-fpga: no bitstream loaded at boot (-8)

Wrap a bitstream, here any file, in an MCUboot image with the size of an FPGA slot as the slot
size, upload it to FPGA slot 0 and load the slot into the FPGA:

.. code-block:: console

   $ imgtool sign --header-size 32 --pad-header --align 4 --version 1.2.3 \
             --slot-size 0x40000 design.rbf fpga.bin
   $ ./fpga_mgmt_client.py -p /dev/pts/10 upload 0 fpga.bin
   200072 of 200072 bytes
   $ ./fpga_mgmt_client.py -p /dev/pts/10 list
   slot 0: version 1.2.3.0, 200000 bytes, loaded at boot
       hash: a11bf79b78f4d909ac452c1761ea473fd8dbe18f98f351d43db65ce0f34b2734
   slot 1: no valid image
   $ ./fpga_mgmt_client.py -p /dev/pts/10 load 0
   $ ./fpga_mgmt_client.py -p /dev/pts/10 status
   active: yes
   info: n/a

The next run of the application loads slot 0 at boot:

.. code-block:: console

   <inf> fpga_mgr: fake-fpga: loading 200000 bytes
   <inf> fpga_fake: fake-fpga: 200000 bytes, CRC-32 0xdf6d38f2
   <inf> fpga_mgr: fake-fpga configured at boot

The client also has the commands ``erase``, which invalidates the image in a slot, and ``boot``,
which selects the slot that is loaded at boot.
