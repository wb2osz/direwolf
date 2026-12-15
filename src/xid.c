
//
//    This file is part of Dire Wolf, an amateur radio packet TNC.
//
//    Copyright (C) 2014, 2016, 2017, 2026  John Langner, WB2OSZ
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



/*------------------------------------------------------------------
 *
 * Module:      xid.c
 *
 * Purpose:   	Encode and decode the info field of XID frames.
 *		
 * Description:	If we originate the connection, and the other end is
 *		capable of AX.25 version 2.2,
 *
 *		 - We send an XID command frame with our capabilities.
 *		 - the other sends back an XID response, possibly
 *			reducing some values to be acceptable there.
 *		 - Both ends use the values in that response.
 *
 *		If the other end originates the connection,
 *
 *		  - It sends XID command frame with its capabilities.
 *		  - We might decrease some of them to be acceptable.
 *		  - Send XID response.
 *		  - Both ends use values in my response.
 *
 * References:	AX.25 Protocol Spec, sections 4.3.3.7 & 6.3.2.
 *
 *---------------------------------------------------------------*/

#include "direwolf.h"

#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <stdio.h>
#include <unistd.h>

#include "textcolor.h"
#include "xid.h"
#include "ax25_link.h"


#define FI_Format_Indicator	0x82	
#define GI_Group_Identifier	0x80

#define PI_Classes_of_Procedures	2	
#define PI_HDLC_Optional_Functions	3	
#define PI_I_Field_Length_Tx		5	// Maximum
#define PI_I_Field_Length_Rx		6	// Maximum
#define PI_Window_Size_Tx		7
#define PI_Window_Size_Rx		8	
#define PI_Ack_Timer			9	// T1
#define PI_Retries			10	// N2
#define PI_Idle_Timer			11	// T3

// Vendor specific range.
#define PI_Compression_Algorithm_Mask	65
#define PI_TX_Window_Bits		66
#define PI_RX_Window_Bits		67


// Forget about the bit order at the physical layer (e.g. HDLC).
// It doesn't matter at all here.  We are dealing with bytes.
// A different encoding could send the bits in the opposite order.

// The first byte must be of the form	0xx0 0001
// The second byte must be of the form	0000 0000
// If we process the two byte "Classes of Procedures" like
// the other multibyte numeric fields, with the more significant
// byte first, we end up with the bit masks below.
// The bit order would be  7 6 5 4 3 2 1 0   15 14 13 12 11 10 9 8

// (This has nothing to do with the HDLC serializing order.
// I'm talking about the way we would normally write binary numbers.)

#define PV_Classes_Procedures_Balanced_ABM	0x0100
#define PV_Classes_Procedures_Half_Duplex	0x2000
#define PV_Classes_Procedures_Full_Duplex	0x4000

// Optional Function bits.

// The numbering of bits and the order over the wire can be a little confusing.
// Octets are sent LSB (bit 0) first.
// So, if we look at the order of the bits coming across the wire, they would be,
// in left to right order:
//
//	0 1 2 3 4 5 6 7     	8 9 10 11 12 13 14 15		16 17 18 19 20 21 22 23
//	First octet		Second octet			Third octet
//
// Example: Suppose first octet had REJ (1), SREJ (2), Extended Address (7) set.
// Order coming across the wire, left to right, would be:
//
//	0 1 1 0 0 0 0 1
//
// Suppose the second octet had 16-bit FCS (11), TEST c/r (13), Modulo 128 (15) set.
//
//				0 0 0 1 0 1 0 1
//
// Same for the third octet with Synchronous Tx (17).
//
//								0 1 0 0 0 0 0 0
//
// Combine them in the order they come across the wire with HDLC, LSB bit 0 .. MSB bit 23,
// in left to right order.
//
//	0 1 1 0 0 0 0 1		0 0 0 1 0 1 0 1		0 1 0 0 0 0 0 0
//
// Up to this point, the least significant bit is on the left because it comes across
// the wire first.
//
// When describing binary numbers, in computer programs, we put the LSB on the right so
// we need to use the reverse bit order for each of the bytes.
//
//	first byte	second byte	third byte
//	10000110	10101000	00000010
//	0x86		0xA8 		0x02
//
// That is precisely what we see in Figure 4.6, Typical XID Frame: 0x86, 0xA8, 0x02.
// That is the order of the octets (bytes) over the wire.
// We are now just writing it with the LSB on the right, not the left.
//
// Based on the spec:
// - The first byte must be of the form		1000 0xx0
// - The second byte must be of the form	1010 xx00
// - The third byte must be of the form		0000 0010
// (In reality we now use bit 21 for Mult-SREJ so make that third byte 00x0 0010.)
//
// An application might decide to handle the 3 bytes separately.
//
// Here we gather them into a single 32 bit variable to handle them as
// a single unit rather than each byte separately.  Originally, the same
// code for accumulating numeric values was used, resulting in a
// confusing bit order.
//
//	(zeros)    (first byte)    (second byte)    (third byte)
//
// The final bit order came out to be in this confusing order:
//     - - - - - - - -  7 6 5 4 3 2 1 0   15 14 13 12 11 10 9 8   23 22 21 20 19 18 17 16
//                      (first octet)     (second octet)          (third octet)
//
// It would be more logical to arrange it like this:
//     - - - - - - - -  23 22 21 20 19 18 17 16   15 14 13 12 11 10 9 8   7 6 5 4 3 2 1 0
//                      (third octet)             (second octet)          (first octet)
//
// It all worked fine but the bit masks looked rather strange.
//
// Now the bit string is in the more obvious, not confusing, order in memory.
// The over the air order is the same as it always was.

#define PV_HDLC_Optional_Functions_REJ_cmd_resp		(1<<1)		// 0x00000002	// bit 1
#define PV_HDLC_Optional_Functions_SREJ_cmd_resp	(1<<2)		// 0x00000004	// bit 2
#define PV_HDLC_Optional_Functions_Extended_Address 	(1<<7)		// 0x00000080	// bit 7

#define PV_HDLC_Optional_Functions_Modulo_8		(1<<10)		// 0x00000400	// bit 10
#define PV_HDLC_Optional_Functions_Modulo_128		(1<<11)		// 0x00000800	// bit 11
#define PV_HDLC_Optional_Functions_TEST_cmd_resp	(1<<13)		// 0x00002000	// bit 13
#define PV_HDLC_Optional_Functions_16_bit_FCS		(1<<15)		// 0x00008000	// bit 15

#define PV_HDLC_Optional_Functions_Synchronous_Tx	(1<<17)		// 0x00020000	// bit 17
#define PV_HDLC_Optional_Functions_Multi_SREJ_cmd_resp 	(1<<21)		// 0x00200000	// bit 21
#define PV_HDLC_Optional_Functions_Segmenter	 	(1<<22)		// 0x00400000	// bit 22

// This is now possible because multi-byte numeric values are handled MSB first
// but this bit string is handled in the opposite order to make the bit numbers
// come out looking more reasonable.  The resulting functionality has not changed.


/*-------------------------------------------------------------------
 *
 * Name:        xid_parse
 *
 * Purpose:    	Decode information part of XID frame into individual values.
 *
 * Inputs:	info		- pointer to information part of frame.
 *
 *		info_len	- Number of bytes in information part of frame.
 *				  Could be 0.
 *
 *		desc_size	- Size of desc.  Seeing 150 result length so make it bigger
 *
 * Outputs:	result		- Structure with extracted values.
 *
 *		desc		- Text description for troubleshooting.
 *
 * Returns:	1 for mostly successful (with possible error messages), 0 for failure.
 *
 * Description:	6.3.2 "The receipt of an XID response from the other station
 *		establishes that both stations are using AX.25 version
 *		2.2 or higher and enables the use of the segmenter/reassembler
 *		and selective reject."
 *
 * Erratum:	That description does not sound quite right.  The reception of
 *		XID does not necessarily enable the use of selective reject.
 *		There is an option bit (2) indicating whether SJEJ is allowed.
 *		Some implementations might also allow Multi-SREJ which is a
 *		different bit (21).
 *
 *		There is a bit (22) for the Segmenter optional feature.  But...
 *		Section 6.6 states, "The segmenter/reassembler procedure is only
 *		enabled if both stations on the link are using AX.25 version
 *		2.2 or higher."  This, and other segmenter mentions, makes it
 *		sound mandatory rather than a negotiated option.
 *
 *		Currently, Dire Wolf always has this enabled for transmission.
 *		It should probably negotiate it as an optional feature.
 *		When user data, to be transmitted, is too large for the max
 *		frame size, we could simply split it into multiple ordinary
 *		frames.  This would be fine for applications that consider the
 *		connected data to be a byte stream rather than records.
 *
 *--------------------------------------------------------------------*/


int xid_parse (unsigned char *info, int info_len, struct xid_param_s *result, char *desc, int desc_size)
{
	strlcpy (desc, "", desc_size);

// What should we do when some fields are missing?

// The  AX.25 v2.2 protocol spec says, for most of these,
//	"If this field is not present, the current values are retained."

// We set the numeric values to our usual G_UNKNOWN to mean undefined and let the caller deal with it.
// rej and modulo are enum so we can't use G_UNKNOWN there.

	result->full_duplex = G_UNKNOWN;
	result->srej = srej_not_specified;
	result->segmenter = 0;
	result->modulo = modulo_unknown;
	result->i_field_length_tx = G_UNKNOWN;
	result->i_field_length_rx = G_UNKNOWN;
	result->window_size_tx = G_UNKNOWN;
	result->window_size_rx = G_UNKNOWN;
	result->ack_timer = G_UNKNOWN;
	result->retries = G_UNKNOWN;


/* Information field is optional but that seems pretty lame. */

	if (info_len <= 0) {
	  return (1);
	}

	unsigned char *p = info;	// Points within info at next thing to be processed.

	// How much of info_len is still remaining, based on value of p.
	// Used to verify that we don't try to go beyond end of info part in frame.
	int remaining = info_len - (int)(p - info);

// Mandatory:
// 1 byte, Format Indicator.
// 1 byte, Group Indicator.
// 2 bytes, Length of group.
 
	if (remaining < 4) {
	  text_color_set (DW_COLOR_ERROR);
	  dw_printf ("XID error: Info length too short for Format and Group Indicators.\n");
	  dw_printf ("XID info part: %02x %02x %02x %02x %02x ... length=%d\n", info[0], info[1], info[2], info[3], info[4], info_len);
	  return 0;
	}

	if (*p != FI_Format_Indicator) {
	  text_color_set (DW_COLOR_ERROR);
	  dw_printf ("XID error: First byte of info field must be Format Indicator, %02x.\n", FI_Format_Indicator);
	  dw_printf ("XID info part: %02x %02x %02x %02x ... length=%d\n", info[0], info[1], info[2], info[3], info_len);
	  return 0;
	}
	p++;

	if (*p != GI_Group_Identifier) {
	  text_color_set (DW_COLOR_ERROR);
	  dw_printf ("XID error: Second byte of info field must be Group Indicator, %d.\n", GI_Group_Identifier);
	  dw_printf ("XID info part: %02x %02x %02x %02x ... length=%d\n", info[0], info[1], info[2], info[3], info_len);
	  return 0;
	}
	p++;

	int group_len = *p++;
	group_len = (group_len << 8) + *p++;

	remaining = info_len - (int)(p - info);	
	if (group_len <= 0 || group_len > remaining) {
	  text_color_set (DW_COLOR_ERROR);
	  dw_printf ("XID error: Group Length %d is zero or extends beyond end of frame.\n", group_len);
	  dw_printf ("XID info part: %02x %02x %02x %02x ... length=%d\n", info[0], info[1], info[2], info[3], info_len);
	  return 0;
	}

// Process Parameter Field Elements.
// Each one has:
//	- Identifier, enumerated value.
//	- Length, number of bytes following.
//	- Byte order:
//		- Numeric Values, Most Significant byte first.
//		- Bit strings, Least Significant byte first.
//			This first bit will end up as LSB and
//			we are future proof if a 4th byte is ever added.

	while (p < info + 4 + group_len) {

	  char stemp[64];

	  int pind = *p++;		// Parameter Identifier
	  int plen = *p++;		// Parameter Length, i.e. number of bytes following.
	  if (plen < 1 || plen > 4) {
	    text_color_set (DW_COLOR_ERROR);
	    dw_printf ("XID error: Parameter Identifier 0x%02x, invalid Parameter Length %d.\n", pind, plen);
	    return (0);
	  }

	  remaining = info_len - (int)(p - info);	
	  if (plen > remaining) {
	    text_color_set (DW_COLOR_ERROR);
	    dw_printf ("XID error: Parameter Identifier 0x%02x, Parameter Length %d extends beyond end of frame.\n", pind, plen);
	    return 0;
	  }

	  // Most parameter values are numeric with MSB first.
	  // Optional Functions is a bit string.  Originally I gathered
	  // it up like a numeric value but the feature bit masks were very
	  // confusing.  Now we put first bit in the LSB and we are
	  // future proofed in case option bits 24-31 are used later.

	  int pval = 0;		// Parameter Value, 1, 2, 3, or 4 bytes.
	  // Above guarantees that 1 <= plen <= 4.
	  for (int j=0; j<plen; j++) {
	    if (pind == PI_HDLC_Optional_Functions) {
	      // Bit string.  First bit over wire into LSB.
	      pval |= *p++ << (j*8);
	    }
	    else {
	      // Numeric value.
	      pval = (pval << 8) + *p++;
	    }
	  }

	  switch (pind) {

	    case PI_Classes_of_Procedures:
	      
	      if ( ! (pval & PV_Classes_Procedures_Balanced_ABM)) {
		// For a while some error messages were disabled due to:
		//  https://groups.io/g/bpq32/topic/113348033#msg44169

		// BPQ32 is sending bytes in wrong order.  That is the problem.
		// https://groups.io/g/ax25/topic/122627436
		// Re-enabling the error messages.  Call them warnings so it is not as scary.

	        text_color_set (DW_COLOR_ERROR);
	        dw_printf ("XID warning: Expected Balanced ABM to be set.\n");
	      }

	      if (pval & PV_Classes_Procedures_Half_Duplex && ! (pval & PV_Classes_Procedures_Full_Duplex)) {
	        result->full_duplex = 0;
	        strlcat (desc, "Half-Duplex ", desc_size);
	      }
	      else if (pval & PV_Classes_Procedures_Full_Duplex && ! (pval & PV_Classes_Procedures_Half_Duplex)) {
	        result->full_duplex = 1;
	        strlcat (desc, "Full-Duplex ", desc_size);
	      }
	      else {
		// For a while some error messages were disabled due to:
		//  https://groups.io/g/bpq32/topic/113348033#msg44169

		// BPQ32 is sending bytes in wrong order.  That is the problem.
		// https://groups.io/g/ax25/topic/122627436
		// Re-enabling the error messages.  Call them warnings so it is not as scary.

	        text_color_set (DW_COLOR_ERROR);
	        dw_printf ("XID warning: Expected one of Half or Full Duplex be set.\n");
	        result->full_duplex = 0;
	      }

	      break;

	    case PI_HDLC_Optional_Functions:	

	      // Pick highest of those offered.

	      if (pval & PV_HDLC_Optional_Functions_REJ_cmd_resp) {
	        strlcat (desc, "REJ ", desc_size);
	      }
	      if (pval & PV_HDLC_Optional_Functions_SREJ_cmd_resp) {
	        strlcat (desc, "SREJ ", desc_size);
	      }
	      if (pval & PV_HDLC_Optional_Functions_Multi_SREJ_cmd_resp) {
	        strlcat (desc, "Multi-SREJ ", desc_size);
	      }
	      if (pval & PV_HDLC_Optional_Functions_Segmenter) {
	        strlcat (desc, "Segmenter ", desc_size);
	      }

	      if (pval & PV_HDLC_Optional_Functions_Multi_SREJ_cmd_resp) {
	        result->srej = srej_multi;
	      }
	      else if (pval & PV_HDLC_Optional_Functions_SREJ_cmd_resp) {
	        result->srej = srej_single;
	      }
	      else if (pval & PV_HDLC_Optional_Functions_REJ_cmd_resp) {
	        result->srej = srej_none;
	      }
	      else {
	        text_color_set (DW_COLOR_ERROR);
	        dw_printf ("XID error: Expected at least one of REJ, SREJ, Multi-SREJ to be set.\n");
	        result->srej = srej_none;
	      }

	      if (pval & PV_HDLC_Optional_Functions_Segmenter) {
	        result->segmenter = 1;
	      }

	      if ((pval & PV_HDLC_Optional_Functions_Modulo_8) && ! (pval & PV_HDLC_Optional_Functions_Modulo_128)) {
	        result->modulo = modulo_8;
	        strlcat (desc, "modulo-8 ", desc_size);
	      }
	      else if ((pval & PV_HDLC_Optional_Functions_Modulo_128) && ! (pval & PV_HDLC_Optional_Functions_Modulo_8)) {
	        result->modulo = modulo_128;
	        strlcat (desc, "modulo-128 ", desc_size);
	      }
	      else {
	        text_color_set (DW_COLOR_ERROR);
	        dw_printf ("XID error: Expected one of Modulo 8 or 128 be set.\n");
	      }

	      if ( ! (pval & PV_HDLC_Optional_Functions_Extended_Address)) {
		// For a while some error messages were disabled due to:
		//  https://groups.io/g/bpq32/topic/113348033#msg44169

		// BPQ32 is sending bytes in wrong order.  That is the problem.
		// https://groups.io/g/ax25/topic/122627436
		// Re-enabling the error messages.  Call them warnings so it is not as scary.

	        text_color_set (DW_COLOR_ERROR);
	        dw_printf ("XID warning: Expected Extended Address to be set.\n");
	      }

	      if ( ! (pval & PV_HDLC_Optional_Functions_TEST_cmd_resp)) {
	        text_color_set (DW_COLOR_ERROR);
	        dw_printf ("XID warning: Expected TEST cmd/resp to be set.\n");
	      }

	      if ( ! (pval & PV_HDLC_Optional_Functions_16_bit_FCS)) {
	        text_color_set (DW_COLOR_ERROR);
	        dw_printf ("XID warning: Expected 16 bit FCS to be set.\n");
	      }

	      if ( ! (pval & PV_HDLC_Optional_Functions_Synchronous_Tx)) {
	        text_color_set (DW_COLOR_ERROR);
	        dw_printf ("XID warning: Expected Synchronous Tx to be set.\n");
	      }

	      break;

	    case PI_I_Field_Length_Tx:	
	      
	      result->i_field_length_tx = pval / 8;

	      snprintf (stemp, sizeof(stemp), "I-Field-Length-Tx=%d ", result->i_field_length_tx);
	      strlcat (desc, stemp, desc_size);

	      if (pval & 0x7) {
	        text_color_set (DW_COLOR_ERROR);
	        dw_printf ("XID error: I Field Length Tx, %d, is not a whole number of bytes.\n", pval);
	      }

	      break;

	    case PI_I_Field_Length_Rx:	
	      
	      result->i_field_length_rx = pval / 8;

	      snprintf (stemp, sizeof(stemp), "I-Field-Length-Rx=%d ", result->i_field_length_rx);
	      strlcat (desc, stemp, desc_size);

	      if (pval & 0x7) {
	        text_color_set (DW_COLOR_ERROR);
	        dw_printf ("XID error: I Field Length Rx, %d, is not a whole number of bytes.\n", pval);
	      }

	      break;

	    case PI_Window_Size_Tx:	

	      result->window_size_tx = pval;

	      snprintf (stemp, sizeof(stemp), "Window-Size-Tx=%d ", result->window_size_tx);
	      strlcat (desc, stemp, desc_size);

	      if (pval < AX25_K_MAXFRAME_EXTENDED_MIN || pval > AX25_K_MAXFRAME_EXTENDED_MAX) {
	        text_color_set (DW_COLOR_ERROR);
	        dw_printf ("XID warning: Window Size Tx, %d, is not in range of %d thru %d.\n", pval,
						AX25_K_MAXFRAME_EXTENDED_MIN, AX25_K_MAXFRAME_EXTENDED_MAX);
	        result->window_size_rx = AX25_K_MAXFRAME_EXTENDED_DEFAULT;
	      }

	      break;

	    case PI_Window_Size_Rx:	

	      result->window_size_rx = pval;

	      snprintf (stemp, sizeof(stemp), "Window-Size-Rx=%d ", result->window_size_rx);
	      strlcat (desc, stemp, desc_size);

	      if (pval < AX25_K_MAXFRAME_EXTENDED_MIN || pval > AX25_K_MAXFRAME_EXTENDED_MAX) {
	        text_color_set (DW_COLOR_ERROR);
	        dw_printf ("XID error: Window Size Rx, %d, is not in range of %d thru %d.\n", pval,
				AX25_K_MAXFRAME_EXTENDED_MIN, AX25_K_MAXFRAME_EXTENDED_MAX);
	        result->window_size_rx = AX25_K_MAXFRAME_EXTENDED_DEFAULT;
	      }

	      break;

	    case PI_Ack_Timer:		// T1, in milliseconds

	      if (pval < AX25_T1V_FRACK_MIN*1000 || pval > AX25_T1V_FRACK_MAX*1000) {
	        text_color_set (DW_COLOR_ERROR);
	        dw_printf ("XID warning: T1 FRACK, %d mSec, is not in range of %d thru %d.\n", pval,
				AX25_T1V_FRACK_MIN*1000, AX25_T1V_FRACK_MAX*1000);
	        pval = AX25_T1V_FRACK_DEFAULT*1000;
	      }

	      result->ack_timer = pval;

	      snprintf (stemp, sizeof(stemp), "Ack-Timer=%d ", result->ack_timer);
	      strlcat (desc, stemp, desc_size);

	      break;

	    case PI_Retries:			// N2.

	      if (pval < AX25_N2_RETRY_MIN || pval > AX25_N2_RETRY_MAX) {
	        text_color_set (DW_COLOR_ERROR);
	        dw_printf ("XID warning: N2 RETRY, %d, is not in range of %d thru %d.\n", pval,
				AX25_N2_RETRY_MIN, AX25_N2_RETRY_MAX);
	        pval = AX25_N2_RETRY_DEFAULT;
	      }

	      result->retries = pval;

	      snprintf (stemp, sizeof(stemp), "Retries=%d ", result->retries);
	      strlcat (desc, stemp, desc_size);

	      break;

		// Maybe later...
		// PI_Compression_Algorithm_Mask
		// PI_TX_Window_Bits
		// PI_RX_Window_Bits

	    default:		
	      break;	// Ignore anything we don't recognize.
	  }
	}

	// p should now point one past last byte in info part.
	if (p != info + info_len) {
	  text_color_set (DW_COLOR_ERROR);
	  dw_printf ("XID error: Frame / Group Length mismatch.\n");	
	}

	return (1);

} /* end xid_parse */


/*-------------------------------------------------------------------
 *
 * Name:        xid_encode
 *
 * Purpose:    	Encode the information part of an XID frame.
 *
 * Inputs:	param->
 *			full_duplex	- As command, am I capable of full duplex operation?
 *					  When a response, are we both?
 *					  0 = half duplex.
 *					  1 = full duplex.
 *
 * 			srej		- Level of selective reject.
 *					  srej_none (use REJ), srej_single, srej_multi
 *					  As command, offer a menu of what I can handle.  (i.e. perhaps multiple bits set)
 *					  As response, take minimum of what is offered and what I can handle. (one bit set)
 *
 *			segmenter	- Should segmenter be used.
 *					  As a command, we say yes, let's do it.
 *					  As a response, record if the other station can handle it.
 *
 *			modulo	- 8 or 128.
 *
 *			i_field_length_rx - Maximum number of bytes I can handle in info part.
 *					    Default is 256.
 *					    Up to 8191 will fit into the field.
 *					    Use G_UNKNOWN to omit this.
 *
 *			window_size_tx
 *				   This is the size of the transmit window that I will use when sending I‑frames.
 *				   - It tells the peer:
 *				      "I will send up to N unacknowledged frames at a time."
 *				   - It defines my outbound pipeline depth.
 *				   - Larger TX window = I can send more before waiting for RR/RNR/ACK.
 *				   This initially comes from the configuration file EMAXFRAME but
 *				   can be scaled back by the XID exchange if the other side doesn't
 *				   have enough buffer space.  Also known as "k".
 *
 *			window_size_rx
 *				   This is the size of the receive window that I can accept from the peer.
 *				   - It tells the peer:
 *				      "You may send me up to N unacknowledged frames before I must ACK."
 *				   - It defines my inbound buffering capability.
 *				   - Larger RX window = the peer can send more before needing my RR.
 *				   I would offer AX25_K_MAXFRAME_EXTENDED_MAX (63) because I don't have memory
 *				   constraints.  I really don't care if the peer negotiates this down.
 *				   I generate an ack, of some sort, at the end of the incoming
 *				   transmission, i.e. when DCD drops.
 *
 *			ack_timer	- Acknowledge timer in milliseconds.
 *					*** describe meaning.  ***
 *				  Default is 3000.
 *				  Use G_UNKNOWN to omit this.
 *
 *			retries		- Allows negotiation of retries.
 *				  Default is 10.
 *				  Use G_UNKNOWN to omit this.
 *
 *		cr	- Is it a command or response?
 *
 * Outputs:	info	- Information part of XID frame.
 *			  Does not include the control byte.
 *			  Use buffer of 40 bytes just to be safe.
#warning make it bigger.
 *
 * Returns:	Number of bytes in the info part.  Should be at most 27(?).
 *		Again, provide a larger space just to be safe in case this ever changes.
 *
 * Description:	6.3.2  "Parameter negotiation occurs at any time. It is accomplished by sending
 *		the XID command frame and receiving the XID response frame. Implementations of
 *		AX.25 prior to version 2.2 respond to an XID command frame with a FRMR response
 *		frame. The TNC receiving the FRMR uses a default set of parameters compatible
 *		with previous versions of AX.25."
 *
 *		"This version of AX.25 implements the negotiation or notification of six AX.25
 *		parameters. Notification simply tells the distant TNC some limit that cannot be exceeded.
 *		The distant TNC can choose to use the limit or some other value that is within the
 *		limits. Notification is used with the Window Size Receive (k) and Information
 *		Field Length Receive (N1) parameters. Negotiation involves both TNCs choosing a
 *		value that is mutually acceptable. The XID command frame contains a set of values
 *		acceptable to the originating TNC. The distant TNC chooses to accept the values
 *		offered, or other acceptable values, and places these values in the XID response.
 *		Both TNCs set themselves up based on the values used in the XID response. Negotiation
 *		is used by Classes of Procedures, HDLC Optional Functions, Acknowledge Timer and Retries."
 *
 * Comment:	I have a problem with "... occurs at any time."  What if we were in the middle
 *		of transferring a large file with k=32 then along comes XID which says switch to modulo 8?
 *
 * Insight:	Or is it Erratum?
 *		After reading the base standards documents, it seems that the XID command should offer
 *		up a menu of all the acceptable choices.  e.g.  REJ, SREJ, Multi-SREJ.  One or more bits
 *		can be set.  The XID response, would set a single bit which is the desired choice from
 *		among those offered.
 *		Should go back and review half/full duplex and modulo.
 *
 *--------------------------------------------------------------------*/


int xid_encode (struct xid_param_s *param, unsigned char *info, cmdres_t cr)
{
	unsigned char *p;
	int len;
	unsigned int x;
	int m = 0;


	p = info;

	*p++ = FI_Format_Indicator;
	*p++ = GI_Group_Identifier;
	*p++ = 0;

	m = 4;		// classes of procedures
	m += 5;		// HDLC optional features
	if (param->i_field_length_tx != G_UNKNOWN) m += 4;
	if (param->i_field_length_rx != G_UNKNOWN) m += 4;
	if (param->window_size_tx != G_UNKNOWN) m += 3;
	if (param->window_size_rx != G_UNKNOWN) m += 3;
	if (param->ack_timer != G_UNKNOWN) m += 4;
	if (param->retries != G_UNKNOWN) m += 3;

	*p++ = m;		// 0x1e if all present.

// "Classes of Procedures" has half / full duplex.

// We always send this.

	*p++ = PI_Classes_of_Procedures;
	*p++ = 2;
	
	x = PV_Classes_Procedures_Balanced_ABM;

	if (param->full_duplex == 1)
	  x |= PV_Classes_Procedures_Full_Duplex;
	else	// includes G_UNKNOWN
	  x |= PV_Classes_Procedures_Half_Duplex;

	*p++ = (x >> 8) & 0xff;
	*p++ = x & 0xff;

// "HDLC Optional Functions" contains REJ/SREJ & modulo 8/128.

// We always send this.
// Watch out for unknown values and do something reasonable.

	*p++ = PI_HDLC_Optional_Functions;

	x = PV_HDLC_Optional_Functions_Extended_Address |
		PV_HDLC_Optional_Functions_TEST_cmd_resp |
		PV_HDLC_Optional_Functions_16_bit_FCS | 
		PV_HDLC_Optional_Functions_Synchronous_Tx;

	//text_color_set (DW_COLOR_ERROR);
	//dw_printf ("******      XID temp hack - test no SREJ      ******\n");
	// param->srej = srej_none;

	if (cr == cr_cmd) {
	  // offer a "menu" of acceptable choices.  i.e. 1, 2 or 3 bits set.
	  switch (param->srej) {
	    case srej_none:
	    default:
	      x |= PV_HDLC_Optional_Functions_REJ_cmd_resp;
	      break;
	    case srej_single:
	      x |= PV_HDLC_Optional_Functions_REJ_cmd_resp |
	           PV_HDLC_Optional_Functions_SREJ_cmd_resp;
	      break;
	    case srej_multi:
	      x |= PV_HDLC_Optional_Functions_REJ_cmd_resp |
	           PV_HDLC_Optional_Functions_SREJ_cmd_resp |
	           PV_HDLC_Optional_Functions_Multi_SREJ_cmd_resp;
	      break;
	  }
	}
	else {
	  // for response, set only a single bit.
	  switch (param->srej) {
	    case srej_none:
	    default:
	      x |= PV_HDLC_Optional_Functions_REJ_cmd_resp;
	      break;
	    case srej_single:
	      x |= PV_HDLC_Optional_Functions_SREJ_cmd_resp;
	      break;
	    case srej_multi:
	      // Why not include single SREJ bit here too?
	      // What is reasoning for set only a single bit?
	      // This was explained earlier:
	      // After reading the X.25 standards documents, it seems that the XID command should offer
	      // up a menu of all the acceptable choices.  e.g.  REJ, SREJ, Multi-SREJ.  One or more bits
	      // can be set.  The XID response, would set a single bit which is the desired choice from
	      // among those offered.
	      // We would not be sending XID response with Multi-SREJ unless the other station sent
	      // an XID command indicating that this was an acceptable choice.
	      // Of course, Multi-SREJ bit implies an SREJ with only a single sequence number is also OK.
	      x |= PV_HDLC_Optional_Functions_Multi_SREJ_cmd_resp;
	      break;
	  }
	}

	if (param->segmenter) {
	  x |= PV_HDLC_Optional_Functions_Segmenter;
	}

	if (param->modulo == modulo_128)
	  x |= PV_HDLC_Optional_Functions_Modulo_128;
	else	// includes modulo_8 and modulo_unknown
	  x |= PV_HDLC_Optional_Functions_Modulo_8;

	// Currently, the spec allows only 24 options bits.
	// We are ready if another 8 are added.
	// Note that this is a bit string, not a numeric value,
	// so the byte order is the opposite.

	if (x & 0xff000000) {
	  *p++ = 4;
	  *p++ = x & 0xff;
	  *p++ = (x >> 8) & 0xff;
	  *p++ = (x >> 16) & 0xff;
	  *p++ = (x >> 24) & 0xff;
	}
	else {
	  *p++ = 3;
	  *p++ = x & 0xff;
	  *p++ = (x >> 8) & 0xff;
	  *p++ = (x >> 16) & 0xff;
	}

// The rest are skipped if undefined values.

// "I Field Length Tx" - max I frame info field length that I would like to send.
// This is in bits.  8191 would be max number of bytes to fit in field.

	if (param->i_field_length_tx != G_UNKNOWN) {
	  *p++ = PI_I_Field_Length_Tx;
	  *p++ = 2;
	  x = param->i_field_length_tx * 8;
	  *p++ = (x >> 8) & 0xff;
	  *p++ = x & 0xff;
	}

// "I Field Length Rx" - max I frame info field length that I am capable of receiving.
// This is in bits.  8191 would be max number of bytes to fit in field.

	if (param->i_field_length_rx != G_UNKNOWN) {
	  *p++ = PI_I_Field_Length_Rx;
	  *p++ = 2;
	  x = param->i_field_length_rx * 8;
	  *p++ = (x >> 8) & 0xff;
	  *p++ = x & 0xff;
	}

// "Window Size Tx"

	if (param->window_size_tx != G_UNKNOWN) {
	  *p++ = PI_Window_Size_Tx;
	  *p++ = 1;
	  *p++ = param->window_size_tx;
	}

// "Window Size Rx"

	if (param->window_size_rx != G_UNKNOWN) {
	  *p++ = PI_Window_Size_Rx;
	  *p++ = 1;
	  *p++ = param->window_size_rx;
	}

// "Ack Timer" milliseconds.  We could handle up to 65535 here.

	if (param->ack_timer != G_UNKNOWN) {
	  *p++ = PI_Ack_Timer;
	  *p++ = 2;
	  *p++ = (param->ack_timer >> 8) & 0xff;
	  *p++ = param->ack_timer & 0xff;
	}

// "Retries."

	if (param->retries != G_UNKNOWN) {
	  *p++ = PI_Retries;
	  *p++ = 1;
	  *p++ = param->retries;
	}

	len = p - info;

	return (len);

} /* end xid_encode */



/*-------------------------------------------------------------------
 *
 * Name:        main
 *
 * Purpose:    	Unit test for other functions here.
 *
 * Description:	Run with:
 *
 *			gcc -DXIDTEST -g xid.c textcolor.o && ./a
 *
 *		Result should be:
 *
 *			XID test:  Success.
 *
 *		with no error messages.
 *
 *--------------------------------------------------------------------*/


#if XIDTEST

/* From Figure 4.6. Typical XID frame, from AX.25 protocol spec, v. 2.2 */
/* This is the info part after a control byte of 0xAF. */

static unsigned char example[27] = {

	/* FI */	0x82,	/* Format indicator */
	/* GI */	0x80,	/* Group Identifier - parameter negotiation */
	/* GL */	0x00,	/* Group length - all of the PI/PL/PV fields */
	/* GL */	0x17,	/* (2 bytes) */
	/* PI */	0x02,	/* Parameter Indicator - classes of procedures */
	/* PL */	0x02,	/* Parameter Length */
#if 0 // Erratum: Example in the protocol spec looks wrong.
	/* PV */	0x00,	/* Parameter Variable - Half Duplex, Async, Balanced Mode */
	/* PV */	0x20,	/*  */
#else  // I think it should be like this instead.
	/* PV */	0x21,	/* Parameter Variable - Half Duplex, Async, Balanced Mode */
	/* PV */	0x00,	/* Reserved */
#endif
	/* PI */	0x03,	/* Parameter Indicator - optional functions */
	/* PL */	0x03,	/* Parameter Length */
	/* PV */	0x86,	/* Parameter Variable - SREJ/REJ, extended addr */ 
	/* PV */	0xA8,	/* 16-bit FCS, TEST cmd/resp, Modulo 128 */
	/* PV */	0x02,	/* synchronous transmit */
	/* PI */	0x06,	/* Parameter Indicator - Rx I field length (bits) */
	/* PL */	0x02,	/* Parameter Length */

// Erratum: The text does not say anything about the byte order for multibyte
// numeric values.  In the example, we have two cases where 16 bit numbers are
// sent with the more significant byte first.

	/* PV */	0x04,	/* Parameter Variable - 1024 bits (128 octets) */
	/* PV */	0x00,	/* */
	/* PI */	0x08,	/* Parameter Indicator - Rx window size */
	/* PL */	0x01,	/* Parameter length */
	/* PV */	0x02,	/* Parameter Variable - 2 frames */
	/* PI */	0x09,	/* Parameter Indicator - Timer T1 */
	/* PL */	0x02,	/* Parameter Length */
	/* PV */	0x10,	/* Parameter Variable - 4096 MSec */
	/* PV */	0x00,	/* */
	/* PI */	0x0A,	/* Parameter Indicator - Retries (N1) */
	/* PL */	0x01,	/* Parameter Length */
	/* PV */	0x03 	/* Parameter Variable - 3 retries */
};

int main (int argc, char *argv[]) {

	struct xid_param_s param;
	struct xid_param_s param2;
	int n;
	unsigned char info[80];	// Currently max of 27 but things can change.
	char desc[256];		// I've seen 150.


/* parse example. */

	n = xid_parse (example, sizeof(example), &param, desc, sizeof(desc));

	text_color_set (DW_COLOR_DEBUG);
	dw_printf ("%d: %s\n", __LINE__, desc);
	fflush (stdout);
	SLEEP_SEC (1);

	text_color_set (DW_COLOR_ERROR);

#ifdef NDEBUG
#error	"This won't work properly if NDEBUG is defined.  It should be undefined in direwolf.h"
#endif
	assert (n==1);
	assert (param.full_duplex == 0);
	assert (param.srej == srej_single);
	assert (param.segmenter == 0);
	assert (param.modulo == modulo_128);
	assert (param.i_field_length_rx == 128);	
	assert (param.window_size_rx == 2);
	assert (param.ack_timer == 4096);	
	assert (param.retries == 3);	

/* encode and verify it comes out the same. */

	n = xid_encode (&param, info, cr_cmd);

	assert (n == sizeof(example));
	n = memcmp(info, example, 27);

	//for (n=0; n<27; n++) {
	//  dw_printf ("%2d  %02x  %02x\n", n, example[n], info[n]);
	//}

	assert (n == 0);
	
/* try a couple different values, no srej. */

	param.full_duplex = 1;
	param.srej = srej_none;
	param.segmenter = 0;
	param.modulo = modulo_8;
	param.i_field_length_rx = 2048;
	param.window_size_rx = 3;
	param.ack_timer = 2345;
	param.retries = 12;

	n = xid_encode (&param, info, cr_cmd);
	n = xid_parse (info, n, &param2, desc, sizeof(desc));

	text_color_set (DW_COLOR_DEBUG);
	dw_printf ("%d: %s\n", __LINE__, desc);
	fflush (stdout);
	SLEEP_SEC (1);

	text_color_set (DW_COLOR_ERROR);

	assert (param2.full_duplex == 1);
	assert (param2.srej == srej_none);
	assert (param2.segmenter == 0);
	assert (param2.modulo == modulo_8);
	assert (param2.i_field_length_rx == 2048);
	assert (param2.window_size_rx == 3);
	assert (param2.ack_timer == 2345);
	assert (param2.retries == 12);

/* Other values, single srej.  Segmenter this time. */

	param.full_duplex = 0;
	param.srej = srej_single;
	param.segmenter = 1;
	param.modulo = modulo_8;
	param.i_field_length_rx = 61;
	param.window_size_rx = 4;
	param.ack_timer = 5555;
	param.retries = 9;

	n = xid_encode (&param, info, cr_cmd);
	n = xid_parse (info, n, &param2, desc, sizeof(desc));

	text_color_set (DW_COLOR_DEBUG);
	dw_printf ("%d: %s\n", __LINE__, desc);
	fflush (stdout);
	SLEEP_SEC (1);

	text_color_set (DW_COLOR_ERROR);

	assert (param2.full_duplex == 0);
	assert (param2.srej == srej_single);
	assert (param2.segmenter == 1);
	assert (param2.modulo == modulo_8);
	assert (param2.i_field_length_rx == 61);
	assert (param2.window_size_rx == 4);
	assert (param2.ack_timer == 5555);
	assert (param2.retries == 9);


/* Other values, multi srej. */

	param.full_duplex = 0;
	param.srej = srej_multi;
	param.segmenter = 0;
	param.modulo = modulo_128;
	param.i_field_length_rx = 61;
	param.window_size_rx = 4;
	param.ack_timer = 5555;
	param.retries = 9;

	n = xid_encode (&param, info, cr_cmd);
	n = xid_parse (info, n, &param2, desc, sizeof(desc));

	text_color_set (DW_COLOR_DEBUG);
	dw_printf ("%d: %s\n", __LINE__, desc);
	fflush (stdout);
	SLEEP_SEC (1);

	text_color_set (DW_COLOR_ERROR);

	assert (param2.full_duplex == 0);
	assert (param2.srej == srej_multi);
	assert (param2.segmenter == 0);
	assert (param2.modulo == modulo_128);
	assert (param2.i_field_length_rx == 61);
	assert (param2.window_size_rx == 4);
	assert (param2.ack_timer == 5555);
	assert (param2.retries == 9);


/* Specify some and not others. */

	param.full_duplex = 0;
	param.srej = srej_single;
	param.segmenter = 0;
	param.modulo = modulo_8;
	param.i_field_length_rx = G_UNKNOWN;
	param.window_size_rx = G_UNKNOWN;
	param.ack_timer = 9999;
	param.retries = G_UNKNOWN;

	n = xid_encode (&param, info, cr_cmd);
	n = xid_parse (info, n, &param2, desc, sizeof(desc));

	text_color_set (DW_COLOR_DEBUG);
	dw_printf ("%d: %s\n", __LINE__, desc);
	fflush (stdout);
	SLEEP_SEC (1);

	text_color_set (DW_COLOR_ERROR);

	assert (param2.full_duplex == 0);
	assert (param2.srej == srej_single);
	assert (param2.segmenter == 0);
	assert (param2.modulo == modulo_8);
	assert (param2.i_field_length_rx == G_UNKNOWN);
	assert (param2.window_size_rx == G_UNKNOWN);
	assert (param2.ack_timer == 9999);
	assert (param2.retries == G_UNKNOWN);

/* Default values for empty info field. */

	n = 0;
	n = xid_parse (info, n, &param2, desc, sizeof(desc));

	text_color_set (DW_COLOR_DEBUG);
	dw_printf ("%d: %s\n", __LINE__, desc);
	fflush (stdout);
	SLEEP_SEC (1);

	text_color_set (DW_COLOR_ERROR);

	assert (param2.full_duplex == G_UNKNOWN);
	assert (param2.srej == srej_not_specified);
	assert (param2.segmenter == 0);
	assert (param2.modulo == modulo_unknown);
	assert (param2.i_field_length_rx == G_UNKNOWN);
	assert (param2.window_size_rx == G_UNKNOWN);
	assert (param2.ack_timer == G_UNKNOWN);
	assert (param2.retries == G_UNKNOWN);


	text_color_set (DW_COLOR_REC);
	dw_printf ("XID test:  Success.\n");	
	
	exit (0);
	
}

#endif

/* end xid.c */
