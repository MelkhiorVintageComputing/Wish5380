// SPDX-License-Identifier: MIT
//
// What the SD path costs, which nothing else here measures.
//
// The rest of the suite checks that bytes arrive and that they are the right
// bytes.  Nothing checks how long they take, and the one timing assertion that
// does exist - `sd_the_card_is_clocked_fast_once_it_is_up` - is a four
// millisecond ceiling whose job is to catch a controller that never left the
// initialisation clock.  A change that halved the transfer rate would pass the
// whole regression.
//
// Everything here is expressed in bytes on the wire or as a ratio, never in
// microseconds.  The suite is built at three clock rates and the SPI divider
// is not the same at all of them, so a figure in time would be a figure about
// the build.  Bytes clocked to the card, and the ratio of an eight-block
// transfer to eight one-block transfers, are properties of the design.

#include "test.h"

using namespace wtb;

namespace {

#define CHECK_SD(EXPR) CHECK_MSG(EXPR, env.sd_drv().last_error())

constexpr uint8_t ST_GOOD = 0x00;

Bytes read6(uint32_t lba, uint8_t n) {
  return Bytes{0x08, uint8_t((lba >> 16) & 0x1f), uint8_t(lba >> 8),
               uint8_t(lba), n, 0};
}
Bytes write6(uint32_t lba, uint8_t n) {
  return Bytes{0x0a, uint8_t((lba >> 16) & 0x1f), uint8_t(lba >> 8),
               uint8_t(lba), n, 0};
}

// Watches the card's clock line for as long as it lives.  Everything the SD
// side costs is visible here: a byte is eight rising edges, and the gap
// between two bytes is the difference between the edges that bracket it.
//
// It attaches on the negative edge like every other model in this testbench,
// which is where the value the RTL produced at the preceding rising edge is
// stable.
struct SpiWatch {
  u64 clocks = 0;       // system clocks seen
  u64 edges = 0;        // rising edges of SCLK, which is bits
  u64 first = 0, last = 0;
  u64 shortest_half = ~u64(0);

  void attach(Env& env) {
    Vtb_top* dut = env.dut();
    env.sim().on_negedge(env.sysclk(), [this, dut]() {
      clocks++;
      bool now = dut->sd_clk_o != 0;
      if (now != prev_) {
        if (last_edge_ != 0 && (clocks - last_edge_) < shortest_half)
          shortest_half = clocks - last_edge_;
        last_edge_ = clocks;
        if (now) {
          if (edges == 0) first = clocks;
          last = clocks;
          edges++;
        }
      }
      prev_ = now;
    });
  }

  void zero() {
    edges = 0;
    first = last = 0;
    shortest_half = ~u64(0);
    last_edge_ = 0;
  }

  u64 bytes() const { return edges / 8; }

 private:
  bool prev_ = false;
  u64 last_edge_ = 0;
};

// 512 payload bytes, plus what the protocol costs around them: the seven byte
// command frame, at least one byte of N(CR) before R1, a byte of token poll
// and two of CRC16.  `doc/sd.md` sets these out; the point of a bound here is
// that a controller which started polling where it need not would show up as
// a larger number rather than as nothing at all.
constexpr u64 READ_BYTES_MAX = 540;
constexpr u64 WRITE_BYTES_MAX = 560;

}  // namespace

TEST(perf_a_single_block_read_clocks_no_more_bytes_than_it_must) {
  env.power_on_reset();
  CHECK(env.wait_card_ready());
  env.card().fill_pattern(5, 0x1234);

  SpiWatch w;
  w.attach(env);
  w.zero();

  SciDriver::Result r =
      env.sd_drv().execute(env.cfg().target_id, read6(5, 1), Bytes(), 512);
  CHECK_SD(r.ok);
  CHECK_EQ(r.status, ST_GOOD);
  CHECK_EQ(r.data, env.card().read_block(5));

  note("one block read clocked " + std::to_string(w.bytes()) +
       " bytes to the card");
  CHECK_MSG(w.bytes() >= 512,
            "only " + std::to_string(w.bytes()) +
                " bytes were clocked, which is not even the payload");
  CHECK_MSG(w.bytes() <= READ_BYTES_MAX,
            "a one block read clocked " + std::to_string(w.bytes()) +
                " bytes, against " + std::to_string(READ_BYTES_MAX) +
                " that the protocol needs");
}

TEST(perf_a_single_block_write_clocks_no_more_bytes_than_it_must) {
  env.power_on_reset();
  CHECK(env.wait_card_ready());

  Bytes payload(512);
  for (size_t i = 0; i < payload.size(); i++) payload[i] = uint8_t(i * 7 + 1);

  SpiWatch w;
  w.attach(env);
  w.zero();

  SciDriver::Result r =
      env.sd_drv().execute(env.cfg().target_id, write6(9, 1), payload, 0);
  CHECK_SD(r.ok);
  CHECK_EQ(r.status, ST_GOOD);
  CHECK_EQ(env.card().read_block(9), payload);

  // The model holds the line low after a write on purpose, so this number
  // carries a busy wait that a different card would size differently.  The
  // bound is loose for that reason; the count is the thing worth having.
  note("one block write clocked " + std::to_string(w.bytes()) +
       " bytes to the card");
  CHECK_MSG(w.bytes() >= 512,
            "only " + std::to_string(w.bytes()) + " bytes were clocked");
  CHECK_MSG(w.bytes() <= WRITE_BYTES_MAX,
            "a one block write clocked " + std::to_string(w.bytes()) +
                " bytes, against " + std::to_string(WRITE_BYTES_MAX) +
                " that the protocol needs");
}

TEST(perf_a_multi_block_read_overlaps_the_bus) {
  env.power_on_reset();
  CHECK(env.wait_card_ready());
  for (uint32_t i = 0; i < 8; i++) env.card().fill_pattern(64 + i, 0x300 + i);

  // One block, to establish what a block costs when nothing is overlapped.
  u64 t0 = env.sim().time_ps();
  SciDriver::Result one =
      env.sd_drv().execute(env.cfg().target_id, read6(64, 1), Bytes(), 512);
  u64 dt_one = env.sim().time_ps() - t0;
  CHECK_SD(one.ok);

  // Eight blocks in one command.  The card's work for block N+1 can happen
  // while the bus is still carrying block N, so this must come in under eight
  // times the single-block cost - and by a margin, or the overlap is not
  // happening and the two merely amortised one command's worth of phases.
  t0 = env.sim().time_ps();
  SciDriver::Result eight =
      env.sd_drv().execute(env.cfg().target_id, read6(64, 8), Bytes(), 8 * 512);
  u64 dt_eight = env.sim().time_ps() - t0;
  CHECK_SD(eight.ok);
  CHECK_EQ(eight.status, ST_GOOD);
  CHECK_EQ(eight.data.size(), size_t(8 * 512));

  // The data has to be right as well as fast; a prefetch that put a block in
  // the wrong bank would be quick and wrong.
  for (uint32_t i = 0; i < 8; i++) {
    Bytes want = env.card().read_block(64 + i);
    Bytes got(eight.data.begin() + i * 512, eight.data.begin() + (i + 1) * 512);
    CHECK_MSG(got == want, "block " + std::to_string(i) + " of eight differs");
  }

  u64 ratio_pct = (dt_eight * 100) / (dt_one * 8);
  note("eight blocks cost " + std::to_string(ratio_pct) +
       "% of eight single blocks");
  CHECK_MSG(ratio_pct <= 80,
            "eight blocks cost " + std::to_string(ratio_pct) +
                "% of eight one-block reads, so the card and the bus are "
                "still taking turns");
}

TEST(perf_a_multi_block_write_overlaps_the_bus) {
  env.power_on_reset();
  CHECK(env.wait_card_ready());

  // A card is at its slowest after a write: the model holds the line low for
  // a while on purpose, because a card that answered instantly would hide a
  // controller that forgot to wait.  That busy time is exactly what the bus
  // can be filling the other bank through.
  Bytes one_block(512);
  for (size_t i = 0; i < one_block.size(); i++) one_block[i] = uint8_t(i ^ 0x5a);
  Bytes eight_blocks;
  for (int b = 0; b < 8; b++)
    for (size_t i = 0; i < 512; i++)
      eight_blocks.push_back(uint8_t((i ^ 0x5a) + b));

  u64 t0 = env.sim().time_ps();
  SciDriver::Result one =
      env.sd_drv().execute(env.cfg().target_id, write6(128, 1), one_block, 0);
  u64 dt_one = env.sim().time_ps() - t0;
  CHECK_SD(one.ok);
  CHECK_EQ(one.status, ST_GOOD);

  t0 = env.sim().time_ps();
  SciDriver::Result eight = env.sd_drv().execute(env.cfg().target_id,
                                                 write6(136, 8), eight_blocks, 0);
  u64 dt_eight = env.sim().time_ps() - t0;
  CHECK_SD(eight.ok);
  CHECK_EQ(eight.status, ST_GOOD);

  // Every block has to have reached the card, and in the right order: a
  // write-behind that took the banks out of turn would be quick and would
  // scramble the disk.
  for (int b = 0; b < 8; b++) {
    Bytes want(eight_blocks.begin() + b * 512,
               eight_blocks.begin() + (b + 1) * 512);
    CHECK_MSG(env.card().read_block(136 + b) == want,
              "block " + std::to_string(b) + " of eight is not on the card");
  }

  u64 ratio_pct = (dt_eight * 100) / (dt_one * 8);
  note("eight blocks written cost " + std::to_string(ratio_pct) +
       "% of eight single blocks");
  CHECK_MSG(ratio_pct <= 85,
            "eight blocks written cost " + std::to_string(ratio_pct) +
                "% of eight one-block writes, so the card and the bus are "
                "still taking turns");
}

TEST_PENDING(perf_the_card_is_clocked_without_gaps_between_bytes,
             "sd_spi has no transmit holding register, so every byte costs "
             "three system clocks of handshake on top of its sixteen") {
  env.power_on_reset();
  CHECK(env.wait_card_ready());
  env.card().fill_pattern(21, 0x99);

  SpiWatch w;
  w.attach(env);
  w.zero();

  u64 t_cmd = env.sim().time_ps();
  SciDriver::Result r =
      env.sd_drv().execute(env.cfg().target_id, read6(21, 1), Bytes(), 512);
  CHECK_SD(r.ok);
  CHECK(w.edges > 8);

  // The shortest half period seen is the divider, and two of them is what a
  // bit costs when nothing is wasted.  Comparing the average against it makes
  // this independent of the clock the suite was built at, which matters
  // because the divider is not the same at 7.8 MHz and at 125 MHz.
  //
  // The command frame is deliberately not pipelined - a byte of it is sent
  // deselected - so a few per cent above the ideal is the frame and not a
  // fault.  Ten is generous and still nowhere near the 18.75% of a shifter
  // that idles between every byte.
  u64 span = w.last - w.first;
  u64 per_bit_x100 = (span * 100) / (w.edges - 1);
  u64 ideal_x100 = w.shortest_half * 200;

  note("the card is clocked at " + std::to_string(per_bit_x100) +
       "/100 system clocks a bit, against an ideal of " +
       std::to_string(ideal_x100) + "/100");

  // Which side is the bottleneck, which is what decides whether making the
  // card faster is worth anything.  `span` is the clocks the card was being
  // clocked for; the rest of the command is the SCSI bus and the phases
  // around it.  A card that occupies well under half the command is a card
  // nobody is waiting for.
  u64 total = env.ticks_for_ps(env.sim().time_ps() - t_cmd);
  note("the card was clocked for " + std::to_string((span * 100) / total) +
       "% of the command");
  CHECK_MSG(per_bit_x100 * 100 <= ideal_x100 * 110,
            "a bit costs " + std::to_string(per_bit_x100) +
                "/100 system clocks against an ideal of " +
                std::to_string(ideal_x100) +
                "/100, so the shifter is idling between bytes");
}

// A host that moves bytes through the pseudo-DMA window instead of a register
// at a time, which is what the Macintosh driver does and what every machine
// here with a DMA controller in front of the chip amounts to.  It is the case
// the SD side's byte rate actually matters in: with programmed I/O the card is
// clocked for well under half the command and nothing is waiting for it.
TEST(perf_a_fast_host_leaves_the_card_as_the_bottleneck) {
  env.power_on_reset();
  CHECK(env.wait_card_ready());
  env.card().fill_pattern(77, 0x2468);

  env.sd_drv().use_pdma = true;

  SpiWatch w;
  w.attach(env);
  w.zero();

  u64 t_cmd = env.sim().time_ps();
  SciDriver::Result r =
      env.sd_drv().execute(env.cfg().target_id, read6(77, 1), Bytes(), 512);
  u64 total = env.ticks_for_ps(env.sim().time_ps() - t_cmd);
  CHECK_SD(r.ok);
  CHECK_EQ(r.status, ST_GOOD);
  CHECK_EQ(r.data, env.card().read_block(77));

  u64 span = w.last - w.first;
  u64 occupancy = (span * 100) / total;
  note("through the pseudo-DMA window the card is clocked for " +
       std::to_string(occupancy) + "% of the command, against " +
       std::to_string(w.bytes()) + " bytes on the wire");

  // The point of the number, and the reason this test exists rather than an
  // argument in a comment: with the bus this fast the card is what the
  // command is waiting for, so what `sd_spi` costs a byte stops being
  // invisible.  Half is a long way below what it measures and still far above
  // the 43% programmed I/O gives.
  CHECK_MSG(occupancy > 50,
            "the card was clocked for only " + std::to_string(occupancy) +
                "% of a pseudo-DMA command, so the bus is still the slow side "
                "and the SD byte rate is not what to work on");
}
