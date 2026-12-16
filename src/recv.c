
// 
//    This file is part of Dire Wolf, an amateur radio packet TNC.
//
//    Copyright (C) 2014, 2015, 2016  John Langner, WB2OSZ
//
//    This program is free software: you can redistribute it and/or modify
//    it under the terms of the GNU General Public License as published by
//    the Free Software Foundation, either version 2 of the License, or
//    (at your option) any later version.
//
//    This program is distributed in the hope that it will be useful,
//    but WITHOUT ANY WARRANTY; without even the implied warranty of
//    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
//    GNU General Public License for more details.
//
//    You should have received a copy of the GNU General Public License
//    along with this program.  If not, see <http://www.gnu.org/licenses/>.
//


/*------------------------------------------------------------------
 *
 * Module:      recv.c
 *
 * Purpose:   	Process audio input for receiving.
 *
 *		This is for all platforms.
 *
 *
 * Description:	In earlier versions, we supported a single audio device
 *		and the main program looped around processing the 
 *		audio samples.  The structure looked like this:
 *
 *		main in direwolf.c:
 *
 *			audio_init()
 *			various other *_init()
 *
 *			loop forever:
 *				s = demod_get_sample.
 *				multi_modem_process_sample(s)
 *				
 *
 *		When a packet is successfully decoded, somebody calls
 *		app_process_rec_frame, also in direwolf.c
 *
 *
 *		Starting in version 1.2, we support multiple audio 
 *		devices at the same time.  We now have a separate
 *		thread for each audio device.   Decoded frames are
 *		sent to a single queue for serial processing.
 *
 *		The new flow looks like this:
 *
 *		main in direwolf.c:
 *
 *			audio_init()
 *			various other *_init()
 *			recv_init()
 *			recv_process()  -- does not return
 *
 *			
 *		recv_init()		This starts up a separate thread
 *					for each audio device.
 *					Each thread reads audio samples and
 *					passes them to multi_modem_process_sample.
 *
 *					The difference is that app_process_rec_frame
 *					is no longer called directly.  Instead
 *					the frame is appended to a queue with dlq_rec_frame.
 *
 *					Received frames can now be processed one at 
 *					a time and we don't need to worry about later
 *					processing being reentrant.
 *				
 *		recv_process()  	This simply waits for something to show up
 *					in the dlq queue and calls app_process_rec_frame
 *					for each.
 *
 *---------------------------------------------------------------*/

//#define DEBUG 1

#include "direwolf.h"

#include <stdio.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include <sys/types.h>
//#include <sys/stat.h>
//#include <sys/ioctl.h>
//#include <fcntl.h>
#include <assert.h>

#ifdef __FreeBSD__
#include <errno.h>
#endif

#include "audio.h"
#include "demod.h"
#include "multi_modem.h"
#include "textcolor.h"
#include "dlq.h"
#include "recv.h"
#include "dtmf.h"
#include "aprs_tt.h"
#include "ax25_link.h"
//#include "ring.h"


#if __WIN32__
static unsigned __stdcall recv_adev_thread (void *arg);
static unsigned __stdcall recv_listen_thread (void *arg);
#else
static void * recv_adev_thread (void *arg);
static void * recv_listen_thread (void *arg);
#endif

static int process_one_sample_per_channel (int a, int first_chan, int num_chan);


static struct audio_s *save_pa;		/* Keep pointer to audio configuration */
					/* for later use. */


/*
 * For RADIOMODE TXONLY with listening before transmit.
 *
 * The transmit thread for a channel asks the receive thread for the
 * channel's audio device to turn on the receiver, with recv_listen_start.
 * The receive thread opens the audio input and runs the demodulators
 * until nobody wants to listen anymore (recv_listen_stop), then closes
 * the audio input again.
 *
 * listen_request	- Number of channels (transmit threads) currently wanting to listen.
 *			  For a stereo device, both channels may want it at the same time.
 * listen_active	- Set by receive thread when audio input is open and being processed.
 * listen_failed	- Set by receive thread when audio input can't be used.
 *			  We don't try again, so we don't produce an error for each transmission.
 */

static dw_mutex_t listen_mutex[MAX_ADEVS];
static volatile int listen_request[MAX_ADEVS];
static volatile int listen_active[MAX_ADEVS];
static volatile int listen_failed[MAX_ADEVS];

#define LISTEN_POLL_MS 10

/*------------------------------------------------------------------
 *
 * Name:        recv_init
 *
 * Purpose:     Start up a thread for each audio device.
 *
 *
 * Inputs:      pa		- Address of structure of type audio_s.
 *				
 *              
 * Returns:     None.
 *
 * Errors:	Exit if error.
 *		No point in going on if we can't get audio.
 *		
 *----------------------------------------------------------------*/



void recv_init (struct audio_s *pa)
{
#if __WIN32__
	HANDLE xmit_th[MAX_ADEVS];
#else
	pthread_t xmit_tid[MAX_ADEVS];
#endif
	int a;

	save_pa = pa;

	for (a=0; a<MAX_ADEVS; a++) {
	  dw_mutex_init (&(listen_mutex[a]));
	  listen_request[a] = 0;
	  listen_active[a] = 0;
	  listen_failed[a] = 0;
	}

	for (a=0; a<MAX_ADEVS; a++) {

	  if (pa->adev[a].defined && pa->radio_mode == RADIO_MODE_TXONLY) {

/*
 * RADIOMODE TXONLY.  No receive thread at all, unless we want to listen
 * before transmitting.  In that case the thread sits idle, without
 * the audio input open, until a transmit thread asks it to listen.
 */
	    if (pa->txonly_listen_ms <= 0) {
	      continue;
	    }

#if __WIN32__
	    xmit_th[a] = (HANDLE)_beginthreadex (NULL, 0, recv_listen_thread, (void*)(ptrdiff_t)a, 0, NULL);
	    if (xmit_th[a] == NULL) {
	      text_color_set(DW_COLOR_ERROR);
	      dw_printf ("FATAL: Could not create audio receive thread for device %d.\n", a);
	      exit(1);
	    }
#else
	    int e;
	    e = pthread_create (&xmit_tid[a], NULL, recv_listen_thread, (void *)(ptrdiff_t)a);

	    if (e != 0) {
	      text_color_set(DW_COLOR_ERROR);
	      dw_printf ("FATAL: Could not create audio receive thread for device %d.\n", a);
	      exit(1);
	    }
#endif
	  }

	  else if (pa->adev[a].defined) {

#if DEBUG
	    text_color_set(DW_COLOR_DEBUG);
	    dw_printf ("recv_init: start up thread, a=%d\n", a);
#endif

#if __WIN32__
	    xmit_th[a] = (HANDLE)_beginthreadex (NULL, 0, recv_adev_thread, (void*)(ptrdiff_t)a, 0, NULL);
	    if (xmit_th[a] == NULL) {
	      text_color_set(DW_COLOR_ERROR);
	      dw_printf ("FATAL: Could not create audio receive thread for device %d.\n", a);
	      exit(1);
	    }
#else
	    int e;
	    e = pthread_create (&xmit_tid[a], NULL, recv_adev_thread, (void *)(ptrdiff_t)a);

	    if (e != 0) {
	      text_color_set(DW_COLOR_ERROR);
	      dw_printf ("FATAL: Could not create audio receive thread for device %d.\n", a);
	      exit(1);
	    }
#endif
	  }

#if DEBUG
	    text_color_set(DW_COLOR_DEBUG);
	    dw_printf ("recv_init: all done\n");
#endif
	}


} /* end recv_init */




/* Try using "hot" attribute for all functions */
/* which are used for each audio sample. */
/* Compiler & linker might gather */
/* them together to improve memory cache performance. */
/* Or maybe it won't make any difference. */

__attribute__((hot))
#if __WIN32__
static unsigned __stdcall recv_adev_thread (void *arg)
#else
static void * recv_adev_thread (void *arg)
#endif
{
	int a = (int)(ptrdiff_t)arg;	// audio device number.
	int eof;
	
	/* This audio device can have one (mono) or two (stereo) channels. */
	/* Find number of the first channel and number of channels. */

	int first_chan =  ADEVFIRSTCHAN(a); 
	int num_chan = save_pa->adev[a].num_channels;

#if DEBUG
	text_color_set(DW_COLOR_DEBUG);
	dw_printf ("recv_adev_thread is now running for a=%d\n", a);
#endif
/*
 * Get sound samples and decode them.
 */
	eof = 0;
	while ( ! eof) 
	{
	  eof = process_one_sample_per_channel (a, first_chan, num_chan);

		/* When a complete frame is accumulated, */
		/* dlq_rec_frame, is called. */

		/* recv_process, below, drains the queue. */

	}  // while !eof on audio stream

// What should we do now?
// Seimply terminate the application?  
// Try to re-init the audio device a couple times before giving up?

	text_color_set(DW_COLOR_ERROR);
	dw_printf ("Terminating after audio device %d input failure.\n", a);
	exit (1);
}


/*------------------------------------------------------------------
 *
 * Name:        process_one_sample_per_channel
 *
 * Purpose:     Get one audio sample for each channel of an audio device
 *		and feed it to the demodulators and DTMF decoder.
 *
 * Inputs:	a		- Audio device number.
 *		first_chan	- First radio channel of the device.
 *		num_chan	- Number of channels, 1 or 2.
 *
 * Returns:     1 for end of file / input failure, 0 otherwise.
 *
 *----------------------------------------------------------------*/

__attribute__((hot))
static int process_one_sample_per_channel (int a, int first_chan, int num_chan)
{
	int eof = 0;
	int audio_sample;
	int c;
	char tt;

	for (c=0; c<num_chan; c++)
	{
	  audio_sample = demod_get_sample (a);

	  if (audio_sample >= 256 * 256)
	    eof = 1;

	  // Future?  provide more flexible mapping.
	  // i.e. for each valid channel where audio_source[] is first_chan+c.
	  multi_modem_process_sample(first_chan + c, audio_sample);


	  /* Originally, the DTMF decoder was always active. */
	  /* It took very little CPU time and the thinking was that an */
	  /* attached application might be interested in this even when */
	  /* the APRStt gateway was not being used.  */

	  /* Unfortunately it resulted in too many false detections of */
	  /* touch tones when hearing other types of digital communications */
	  /* on HF.  Starting in version 1.0, the DTMF decoder is active */
	  /* only when the APRStt gateway is configured. */

	  /* The test below allows us to listen to only a single channel for */
	  /* for touch tone sequences.  The DTMF decoder and the accumulation */
	  /* of digits into a sequence maintain separate data for each channel. */
	  /* We should be able to accept touch tone sequences concurrently on */
	  /* all channels.  The only issue is when a complete sequence is */
	  /* sent to aprs_tt_sequence which doesn't have separate data for each */
	  /* channel.  This shouldn't be a problem unless we have multiple */
	  /* sequences arriving at the same instant. */

	  if (save_pa->achan[first_chan + c].dtmf_decode != DTMF_DECODE_OFF) {
	    tt = dtmf_sample (first_chan + c, audio_sample/16384.);
	    if (tt != ' ') {
	      aprs_tt_button (first_chan + c, tt);
	    }
	  }
	}  // for c is just 0 or 0 then 1

	return (eof);
}


/*------------------------------------------------------------------
 *
 * Name:        recv_listen_thread
 *
 * Purpose:     Receive thread for an audio device with RADIOMODE TXONLY.
 *
 * Description:	The audio input is normally closed and no demodulator runs.
 *		When a transmit thread calls recv_listen_start, we open the
 *		audio input and process samples just like normal operation,
 *		so the channel busy (DCD) status is updated and any frames
 *		heard are processed as usual.  When everybody has called
 *		recv_listen_stop, the audio input is closed again.
 *
 *----------------------------------------------------------------*/

#if __WIN32__
static unsigned __stdcall recv_listen_thread (void *arg)
#else
static void * recv_listen_thread (void *arg)
#endif
{
	int a = (int)(ptrdiff_t)arg;	// audio device number.
	int first_chan =  ADEVFIRSTCHAN(a);
	int num_chan = save_pa->adev[a].num_channels;

	while (1) {

	  // Wait, with audio input closed, until someone wants to listen.

	  while (listen_request[a] == 0) {
	    SLEEP_MS (LISTEN_POLL_MS);
	  }

	  if (audio_in_start(a) < 0) {
	    text_color_set(DW_COLOR_ERROR);
	    dw_printf ("RADIOMODE TXONLY: Can't turn on audio input for device %d.\n", a);
	    dw_printf ("Transmitting without first checking whether the channel is clear.\n");
	    listen_failed[a] = 1;
	    break;
	  }

	  listen_active[a] = 1;

	  while (listen_request[a] > 0) {
	    if (process_one_sample_per_channel (a, first_chan, num_chan)) {
	      text_color_set(DW_COLOR_ERROR);
	      dw_printf ("RADIOMODE TXONLY: Audio input failure for device %d.\n", a);
	      dw_printf ("Transmitting without first checking whether the channel is clear.\n");
	      listen_failed[a] = 1;
	      break;
	    }
	  }

	  audio_in_stop(a);
	  listen_active[a] = 0;

	  if (listen_failed[a]) break;
	}

#if __WIN32__
	return (0);
#else
	return (NULL);
#endif
}


/*------------------------------------------------------------------
 *
 * Name:        recv_listen_start
 *
 * Purpose:     For RADIOMODE TXONLY, turn on the receiver for the audio
 *		device of a radio channel.  Called by the transmit thread.
 *
 * Inputs:	chan	- Radio channel.
 *
 * Returns:     1 if receiver is now running.
 *		0 if not (not TXONLY with listening, or the audio input can't be used).
 *		Caller must call recv_listen_stop in either case.
 *
 *----------------------------------------------------------------*/

#define LISTEN_START_TIMEOUT_MS 2000

int recv_listen_start (int chan)
{
	int a, n;

	if (save_pa == NULL || save_pa->radio_mode != RADIO_MODE_TXONLY || save_pa->txonly_listen_ms <= 0) {
	  return (0);
	}
	assert (chan >= 0 && chan < MAX_RADIO_CHANS);
	a = ACHAN2ADEV(chan);

	dw_mutex_lock (&(listen_mutex[a]));
	listen_request[a]++;
	dw_mutex_unlock (&(listen_mutex[a]));

	for (n = 0; n < LISTEN_START_TIMEOUT_MS / LISTEN_POLL_MS; n++) {
	  if (listen_active[a]) return (1);
	  if (listen_failed[a]) return (0);
	  SLEEP_MS (LISTEN_POLL_MS);
	}
	return (listen_active[a]);
}


/*------------------------------------------------------------------
 *
 * Name:        recv_listen_stop
 *
 * Purpose:     Counterpart of recv_listen_start.
 *
 *----------------------------------------------------------------*/

void recv_listen_stop (int chan)
{
	int a;

	if (save_pa == NULL || save_pa->radio_mode != RADIO_MODE_TXONLY || save_pa->txonly_listen_ms <= 0) {
	  return;
	}
	assert (chan >= 0 && chan < MAX_RADIO_CHANS);
	a = ACHAN2ADEV(chan);

	dw_mutex_lock (&(listen_mutex[a]));
	if (listen_request[a] > 0) listen_request[a]--;
	dw_mutex_unlock (&(listen_mutex[a]));
}






void recv_process (void) 
{

	struct dlq_item_s *pitem;

	while (1) {

	  int timed_out;

	  double timeout_value =  ax25_link_get_next_timer_expiry();

	  timed_out = dlq_wait_while_empty (timeout_value);


#if DEBUG
	  text_color_set(DW_COLOR_DEBUG);
	  dw_printf ("recv_process: woke up, timed_out=%d\n", timed_out);
#endif 

	  if (timed_out) {

#if DEBUG
	    text_color_set(DW_COLOR_ERROR);
	    dw_printf ("recv_process: time waiting on dlq.  call dl_timer_expiry.\n");
#endif

	    dl_timer_expiry ();
	  }
	  else {
	    int ok;
	    pitem = dlq_remove ();

#if DEBUG
	    text_color_set(DW_COLOR_DEBUG);
	    dw_printf ("recv_process: dlq_remove() returned pitem=%p\n", pitem);
#endif

	    if (pitem != NULL) {
	      switch (pitem->type) {

	        case DLQ_REC_FRAME:
/*
 * This is the traditional processing.
 * For all frames:
 *	- Print in standard monitoring format.
 *	- Send to KISS client applications.
 *	- Send to AGw client applications in raw mode.
 * For APRS frames:
 *	- Explain what it means.
 *	- Send to Igate.
 *	- Digipeater.
 */

		  ok = app_process_rec_packet (pitem->chan, pitem->subchan, pitem->slice, pitem->pp, pitem->alevel, pitem->fec_type, pitem->retries, pitem->spectrum);


/*
 * Link processing.
 */
	          if (ok) {
	            lm_data_indication(pitem);
	          }
	          break;


	        case DLQ_CONNECT_REQUEST:

	          dl_connect_request (pitem);
	          break;

	        case DLQ_DISCONNECT_REQUEST:

	          dl_disconnect_request (pitem);
	          break;

	        case DLQ_XMIT_DATA_REQUEST:

	          dl_data_request (pitem);
	          break;

	        case DLQ_REGISTER_CALLSIGN:

	          dl_register_callsign (pitem);
	          break;

	        case DLQ_UNREGISTER_CALLSIGN:

	          dl_unregister_callsign (pitem);
	          break;

	        case DLQ_OUTSTANDING_FRAMES_REQUEST:

	          dl_outstanding_frames_request (pitem);
	          break;

		case DLQ_CHANNEL_BUSY:

	          lm_channel_busy (pitem);
	          break;

		case DLQ_SEIZE_CONFIRM:

	          lm_seize_confirm (pitem);
	          break;

	        case DLQ_CLIENT_CLEANUP:

	          dl_client_cleanup (pitem);
	          break;

	      }

	      dlq_delete (pitem);
	    }
#if DEBUG
	    else {
	      text_color_set(DW_COLOR_DEBUG);
	      dw_printf ("recv_process: spurious wakeup. (Temp debugging message - not a problem if only occasional.)\n");
	    }
#endif
	  }

	}

} /* end recv_process */



/* end recv.c */

