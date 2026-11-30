/*
 * opera-boot (GPL-2.0-only): clean-room minimal 3DO bootstrapper.
 *
 * mei.c: CLIO expansion-bus PIO + the MEI CD command wire protocol.
 *
 * Protocol (unit 0):
 *   - select the unit by writing its id to XB_SEL, read XB_POLL.
 *   - squirt a 7-byte command to XB_CMDSTAT.
 *   - collect status bytes while STAT_VALID is set; a block read also
 *     drains one complete sector from XB_DATA when READ_VALID appears.
 *   - the last status byte carries the error bit (0x10).
 */
#include "opera-boot.h"

#define STATBUF_CAP 16

static u8   g_statbuf[STATBUF_CAP];
static u32  g_statcnt;

/* Poll iterations before declaring the drive dead.  Conservatively
 * bounded so an empty/absent drive fails fast back to the banner. */
#define POLL_TIMEOUT 4000000L

static u8 sel_poll(void)
{
	XB_SEL = 0;
	return (u8)XB_POLL;
}

// Last status byte: carries the CDMEI_* error/door/disc-in bits.
static
int
_last_stat(void)
{
  if((g_statcnt == 0) || (g_statcnt > STATBUF_CAP))
    return -1;

  return g_statbuf[(g_statcnt - 1)];
}


static
void
_drain_block(u8 *dst_)
{
  u32 remaining;

  // READ_VALID announces the whole sector; no per-byte polls are needed.
  for(remaining = DISC_BLOCK_SIZE; remaining != 0; remaining--)
    *dst_++ = (u8)XB_DATA;
}


static
void
_collect_status_byte(void)
{
  if(g_statcnt < STATBUF_CAP)
    g_statbuf[g_statcnt] = (u8)XB_CMDSTAT;
  g_statcnt++;
}


// A NULL sink collects only the reply; read status and data may arrive in either order.
// The sink belongs to this invocation, even if a hardware fault unwinds it.
static
int
_collect_reply(u8 *dst_)
{
  u32 timeout;
  int status_complete = 0;
  int data_pending = (dst_ != NULL);

  g_statcnt = 0;
  for(timeout = POLL_TIMEOUT; timeout != 0; timeout--)
    {
      u8 poll = sel_poll();

      if((status_complete == 0) && ((poll & XBUS_POLL_STAT_VALID) != 0))
        _collect_status_byte();
      else if((status_complete == 0) && (g_statcnt != 0))
        {
          int status = _last_stat();

          if((dst_ != NULL) && ((status < 0) || ((status & CDMEI_ERROR) != 0)))
            return -1;

          status_complete = 1;
        }

      if((data_pending != 0) && ((poll & XBUS_POLL_READ_VALID) != 0))
        {
          _drain_block(dst_);
          data_pending = 0;
        }

      if((status_complete != 0) && (data_pending == 0))
        return 0;
    }

  return -1;
}


static
void
_send_command(u8 b0_, u8 b1_, u8 b2_, u8 b3_, u8 b4_, u8 b5_, u8 b6_)
{
  XB_CMDSTAT = b0_;
  XB_CMDSTAT = b1_;
  XB_CMDSTAT = b2_;
  XB_CMDSTAT = b3_;
  XB_CMDSTAT = b4_;
  XB_CMDSTAT = b5_;
  XB_CMDSTAT = b6_;
}


static
int
_squirt7(u8 b0_, u8 b1_, u8 b2_, u8 b3_, u8 b4_, u8 b5_, u8 b6_)
{
  _send_command(b0_, b1_, b2_, b3_, b4_, b5_, b6_);
  return _collect_reply(NULL);
}


// Attach to MEI unit 0, acknowledge media access, then flush stale status.
// A CURRENT latch needs a real CLRDIP reset before CMDSTAT becomes accessible.
int
mei_init(void)
{
  u8 poll;
  u32 timeout = POLL_TIMEOUT;

  XB_SEL = 0;
  while((XB_SETEXPCTL & XB_CPUHASXBUS) == 0)
    {
      if(--timeout == 0)
        return -1;
    }

  poll = (u8)XB_POLL;
  XB_POLL = (u32)(poll | XBUS_POLL_MEDIA_ACCESS);
  if(((XB_DIPIR1 | XB_DIPIR2) & XBUS_DIPIR_CURRENT) != 0)
    ob_dipir_reset();
  timeout = POLL_TIMEOUT;
  while((poll & XBUS_POLL_STAT_VALID) != 0)
    {
      (void)XB_CMDSTAT;
      poll = sel_poll();
      if(--timeout == 0)
        return -1;
    }

  return 0;
}


/* 0x82: device error/door/spin status */
int mei_dev_error(void)
{
	if (_squirt7(MEI_DEVERROR, 0, 0, 0, 0, 0, 0))
		return -1;
	return _last_stat();
}

void mei_spin_up(void)
{
	(void)_squirt7(MEI_SPINUP, 0, 0, 0, 0, 0, 0);
}

int mei_disc_info(DiscInfo *di)
{
	u32 i;
	if (_squirt7(MEI_DISCINFO, 0, 0, 0, 0, 0, 0))
		return -1;
	if (_last_stat() & CDMEI_ERROR)
		return -1;
	for (i = 0; i < sizeof(*di); i++)
		((u8 *)di)[i] = (i < g_statcnt) ? g_statbuf[i] : 0;
	return 0;
}

int mei_session_info(u8 *flags)
{
	if (_squirt7(MEI_SESSIONINFO, 0, 0, 0, 0, 0, 0))
		return -1;
	if (_last_stat() & CDMEI_ERROR)
		return -1;
	*flags = (g_statcnt > 1) ? g_statbuf[1] : 0;
	return 0;
}

int mei_read_toc(u8 track, TOCInfo *toc)
{
	u32 i;
	if (_squirt7(MEI_READTOC, 0, track, 0, 0, 0, 0))
		return -1;
	if (_last_stat() & CDMEI_ERROR)
		return -1;
	for (i = 0; i < sizeof(*toc); i++)
		((u8 *)toc)[i] = (i < g_statcnt) ? g_statbuf[i] : 0;
	return 0;
}

// Single-block read, exactly one "10 msf 00 00 01" on the wire.
int
mei_read_block(u32 blk_, u8 *dst_)
{
  u32 minutes;
  u32 remainder;
  u32 seconds;
  u32 frames;

  if(dst_ == NULL)
    return -1;

  minutes = ob_udiv(blk_, (FRAMEperSEC * SECperMIN));
  remainder = (blk_ - (minutes * (FRAMEperSEC * SECperMIN)));
  seconds = ob_udiv(remainder, FRAMEperSEC);
  frames = (remainder - (seconds * FRAMEperSEC));
  _send_command(MEI_READBLOCK, (u8)minutes, (u8)seconds, (u8)frames, 0, 0, 1);
  return _collect_reply(dst_);
}


// Pace retries by observed VCNT transitions, with a fresh limit for each line.
int
mei_wait_lines(u32 lines_)
{
  u32 vcnt;

  if(lines_ == 0)
    return 0;

  vcnt = (CLIO_VCNT & VCNT_MASK);
  while(lines_ != 0)
    {
      u32 polls;
      u32 next;

      for(polls = OB_VIDEO_POLL_LIMIT; polls != 0; polls--)
        {
          next = (CLIO_VCNT & VCNT_MASK);
          if(next != vcnt)
            break;
        }

      if(polls == 0)
        return -1;

      vcnt = next;
      lines_--;
    }

  return 0;
}
