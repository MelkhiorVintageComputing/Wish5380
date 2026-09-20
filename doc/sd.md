# The SD card

`src/blk_sd.sv`, over `src/sd_spi.sv`, is what sits behind the block interface
the SCSI target reaches storage through.  The target asks for one 512-byte
block at a time and never sees a card.  `doc/block.md` is the interface itself,
and is the thing to read before writing a second back end; this document is
what is on the far side of it.

The whole card is one drive, and one drive is a whole card.  That is the
simplest thing that works and not the only sensible thing; `doc/storage.md`
records what the devices that solved this before us do instead, and why
several drives on one card means several SCSI IDs rather than several logical
units.

SPI mode, not the native four-bit bus.  It is slower - one bit a clock rather
than four - and what it buys is that every card supports it and the protocol is
small enough to be read in one sitting.

**Which side is the bottleneck depends on the host, and both answers are
measured.**  This document used to say the SCSI side was slower either way,
comparing 25 MHz of SPI against the 1.5 MB/s a 5380 manages asynchronously.
That is true of streaming bandwidth and it was the wrong comparison: what cost
the throughput was not either side's rate but the two of them taking turns,
and nothing measured it.  `perf_` now does.  Through programmed I/O the card
is clocked for 39% of a single-block read and the bus is the slow side;
through the pseudo-DMA window it is 64% and the card is.  Same design, same
card - the difference is entirely the host.

Two things came out of measuring rather than arguing.  `scsi_targ` keeps two
sector-buffer banks, so the card fills block N+1 while the bus is still
carrying block N: eight blocks in one command cost 62% of eight separate ones
where they cost 97% before.  And `sd_spi` holds one byte of lookahead, so a
data phase clocks at exactly two system clocks a bit rather than 2.37 - it
used to idle for three clocks between every byte, which is 15.8% of the SD
side and was invisible to every test in the suite.

## Where answers come from

The **SD Physical Layer Simplified Specification** is the authority on what a
card must do.  The SD Association publishes it free of charge at
<https://www.sdcard.org/downloads/pls/>, behind a terms page that has to be
accepted by hand - which is why it is not fetched by any script here.  Cite it
by version and section the way the SCSI side cites datasheet pages.

**`doc/drivers/SD/` is the authority on what a host actually does**, which is
the different and often more useful question.  Three independent SPI-mode
hosts are kept there - Linux's `mmc_spi.c`, U-Boot's, and ChaN's FatFs
`sdmm.c` - on the same principle as the four 5380 drivers: where they agree
the sequence belongs to the card, and where they disagree there is something
to settle.  `doc/drivers/SD/README.md` indexes the passages that answer
specific questions, and records the one disagreement that has already changed
this design - see *CRC* below.

## Coming up

The sequence is the one every SPI-mode driver performs, and the order is not
negotiable: a card sent these out of order does not come up.

| step | why |
|------|-----|
| ≥ 74 clocks, deselected, line high | the card finishes its internal power-up |
| CMD0 | into SPI mode |
| CMD8 | does it know the 2.00 spec?  A card that answers "illegal command" is a version 1 card |
| CMD55 + ACMD41, repeatedly | until it stops reporting idle.  This is where the time goes: most of a second, on a real card |
| CMD58 | the OCR, whose Card Capacity Status bit says how blocks are addressed |
| CMD16 | fix the block length at 512, and only for a card that is addressed in bytes.  A high-capacity card has no other length, so it is skipped entirely - as FatFs skips it for every SDv2 card (`doc/drivers/SD/FatFs/sdmm.c:432`) |
| CMD9 | the CSD, which is where the capacity comes from |

All of it at no more than 400 kHz, because that is all a card will accept until
it is up.  Afterwards the divider changes and the same logic runs at 25 MHz.
That change of gear is worth a test of its own: a controller that never made it
would move data correctly and be sixty times slower, and no test that only
checked the bytes would notice.

25 MHz is one bit every two system clocks at the default 50 MHz build, and a
byte now costs exactly sixteen.  It cost nineteen until `sd_spi` grew a
holding register: one clock to register `go_i`, one to load the shifter and
one for `done_o` before the sequencer's gate reopened.  Only the data phase of
a read is handed bytes a byte ahead, because only there is the next byte known
without looking at the answer - every polling state still pays the gap, and
there are about fifteen such bytes against 512 that do not.

## Two things that are easy to get subtly wrong

Both are pinned by a test, and both were checked by mutating the RTL until the
test failed.

* **A version 1 card is addressed by byte offset and a version 2 card by block
  number.**  Below four gibibytes either kind is legal and real ones of both
  exist.  Getting it backwards reads sector zero for everything on a small
  card, and reads far off the end on a large one.
* **The two CSD layouts state the size in quite different ways** - a version 1
  card gives a size, a multiplier and a block length, a version 2 card gives a
  count of half-megabytes.  Reading one as the other gives a disk of the right
  shape and the wrong size, which shows up only when a filesystem runs off the
  end of it.

## How a command is framed

Three things about the frame are not obvious from the command table, and all
three were wrong here until `cosim/sdcheck` drove this back end against a card
model written by somebody else.  Each is now what all three drivers in
`doc/drivers/SD/` do.

* **Seventy-four clocks means seventy-four, with the card deselected.**  The
  power-up burst is ten bytes and the card is selected on a state of its own
  *after* the tenth, because asserting /CS alongside the last transfer sends
  that byte selected and leaves seventy-two - two short of what a card is
  entitled to wait for.  Nothing counted them until the harness did; the RTL
  comment said eighty and meant it, and the code did not.
* **A byte of ones goes in front of every command.**  The specification calls
  the gap N(RC) and gives it as eight clocks between a response and the next
  command.  U-Boot writes it into the frame (`cmdo[0] = 0xff`,
  `u-boot/mmc_spi.c:103`), Linux does the same and says why - "an all-ones
  byte to ensure the card is ready" (`Linux/mmc_spi.c:412`) - and FatFs gets it
  from clocking a dummy byte in `select()`.  This used to send the command
  byte immediately after the response byte.
* **/CS is released between commands.**  That gap byte goes out deselected, so
  every command is framed the way U-Boot frames one with `SPI_XFER_BEGIN` and
  `SPI_XFER_END`, Linux with a message that leaves chipselect active and then
  ends, and FatFs with an explicit `deselect(); select();`.  Holding /CS low
  for a whole session, which is what this did, is legal and unusual - and a
  card that resynchronises when it is deselected never gets the chance.

None of the three stopped the design working against our own card model,
because our own card model was written from the same reading and did not care
about any of them.  That is the whole argument for having a second opinion.

## CRC

**CRC7 is computed for every command**, and the two famous constants - `0x95`
for CMD0, `0x87` for CMD8 - fall out of the arithmetic rather than being
written down.

This used to be the other way round, and the reason for the change is worth
recording because the old text stated a fact that was not one.  It said the
constants were enough and that "every SPI-mode driver in existence carries the
same two constants for the same reason".  Setting three independent SPI-mode
hosts side by side - which is what `doc/drivers/SD/` is for - shows one of them
does that and two do not:

| driver | the CRC byte |
|---|---|
| `FatFs/sdmm.c:345-347` | `0x01`, except `0x95` for CMD0 and `0x87` for CMD8 |
| `Linux/mmc_spi.c:424` | `crc7_be(0, cp + 1, 5) \| 0x01` - always |
| `u-boot/mmc_spi.c:109` | `(crc7(0, &cmdo[1], 5) << 1) \| 0x01` - always |

Linux says why at `mmc_spi.c:415`: *"crc7 (plus end bit) ... always computed,
it's cheap"*.

Both are legal.  A card in SPI mode does not check the CRC until CMD59 turns
checking on, and CMD0 and CMD8 are checked whatever the setting - which is why
the two-constant version works, and why those two constants are famous.  What
is not legal is the inference the old text drew from it: that a host need
never compute one.  A card with checking enabled rejects every command from
such a host, and so does any card model written to the stricter reading.
ZipCPU's is: it asserts on a bad CRC7 and has no CMD59 to turn checking off.

Computing it costs a seven-bit shift register.  Not computing it costs the
ability to talk to a card in a state the specification allows.  So `blk_sd`
computes it, `tb/cpp/sd_card.cpp` checks it on every command - deliberately
stricter than a card in its default state has to be - and
`layout_the_two_known_command_crcs` pins the arithmetic to the two constants
the drivers write down, so that the RTL and the model cannot agree on the same
mistake.

**CRC16 on read data is checked**, and that is a deliberate departure from what
most SPI-mode drivers bother with.  Nothing obliges a host to look at it -
U-Boot's is behind `CONFIG_MMC_SPI_CRC_ON` (`u-boot/mmc_spi.c:208`) and off by
default - but the card computes it over every block it sends, and it is the
only thing standing between a marginal card and a silently corrupt sector
arriving on the SCSI bus as good data.  A wrong CRC becomes a MEDIUM ERROR
with UNRECOVERED READ ERROR, which is what a real drive would have reported.

## What it does not do

* **No multi-block transfers**, and the reason is now a measurement rather
  than an assumption.  CMD18 and CMD25 would move several blocks per command,
  saving the seven-byte command frame, the N(CR) wait and the card's own read
  access time on every block after the first.  A one-block read clocks 527
  bytes to the card against 512 of payload, so that is about 3% of the wire -
  and since `scsi_targ` grew a second bank the card's work for block N+1
  happens while the bus is still carrying block N, which means nothing is
  waiting for those bytes.  It would pay when the host is faster than the
  card, which means a DMA board rather than programmed I/O.

  Against that it costs the only independent reading the SD side has.  ZipCPU's
  SDSPISIM answers CMD12, CMD18 and CMD25 with `assert(0 && "Not Implemented")`,
  so `make -C cosim/sdcheck check` would abort rather than fail, and keeping it
  would mean writing multi-block into that model and into `tb/cpp/sd_card.cpp`
  both - the same author and the same reading, which is the failure mode
  `cosim/sdcheck` exists to remove.  `perf_a_multi_block_read_overlaps_the_bus`
  is where the number to reopen this with would come from.
* **No card detect or write protect.**  Both are switches in the socket rather
  than anything the card says, and belong to the board.
* **No SDIO, no MMC, no SDUC.**  The initialisation would need more branches
  and nothing here would use them.
