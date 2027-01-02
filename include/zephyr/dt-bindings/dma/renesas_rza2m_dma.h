/*
 * Copyright (c) 2025 Renesas Electronics Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief DMA request IDs for the RZ/A2M slot devicetree cell.
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_DMA_RENESAS_RZA2M_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_DMA_RENESAS_RZA2M_H_

/** Memory-to-memory transfer (software triggered) */
#define RZA2M_DMA_MEM_2_MEM 0x0U

/** OSTM0 timer interrupt */
#define RZA2M_DMA_RS_OSTM0TINT 1U
/** OSTM1 timer interrupt */
#define RZA2M_DMA_RS_OSTM1TINT 2U
/** OSTM2 timer interrupt */
#define RZA2M_DMA_RS_OSTM2TINT 3U

/** MTU channel 0, compare match/input capture A */
#define RZA2M_DMA_RS_TGIA_0 4U
/** MTU channel 0, compare match/input capture B */
#define RZA2M_DMA_RS_TGIB_0 5U
/** MTU channel 0, compare match/input capture C */
#define RZA2M_DMA_RS_TGIC_0 6U
/** MTU channel 0, compare match/input capture D */
#define RZA2M_DMA_RS_TGID_0 7U

/** MTU channel 1, compare match/input capture A */
#define RZA2M_DMA_RS_TGIA_1 8U
/** MTU channel 1, compare match/input capture B */
#define RZA2M_DMA_RS_TGIB_1 9U

/** MTU channel 2, compare match/input capture A */
#define RZA2M_DMA_RS_TGIA_2 10U
/** MTU channel 2, compare match/input capture B */
#define RZA2M_DMA_RS_TGIB_2 11U

/** MTU channel 3, compare match/input capture A */
#define RZA2M_DMA_RS_TGIA_3 12U
/** MTU channel 3, compare match/input capture B */
#define RZA2M_DMA_RS_TGIB_3 13U
/** MTU channel 3, compare match/input capture C */
#define RZA2M_DMA_RS_TGIC_3 14U
/** MTU channel 3, compare match/input capture D */
#define RZA2M_DMA_RS_TGID_3 15U

/** MTU channel 4, compare match/input capture A */
#define RZA2M_DMA_RS_TGIA_4 16U
/** MTU channel 4, compare match/input capture B */
#define RZA2M_DMA_RS_TGIB_4 17U
/** MTU channel 4, compare match/input capture C */
#define RZA2M_DMA_RS_TGIC_4 18U
/** MTU channel 4, compare match/input capture D */
#define RZA2M_DMA_RS_TGID_4 19U
/** MTU channel 4, overflow/underflow interrupt of TCNT */
#define RZA2M_DMA_RS_TCIV_4 20U

/** MTU channel 5, compare match/input capture U */
#define RZA2M_DMA_RS_TGIU_5 21U
/** MTU channel 5, compare match/input capture V */
#define RZA2M_DMA_RS_TGIV_5 22U
/** MTU channel 5, compare match/input capture W */
#define RZA2M_DMA_RS_TGIW_5 23U

/** MTU channel 6, compare match/input capture A */
#define RZA2M_DMA_RS_TGIA_6 24U
/** MTU channel 6, compare match/input capture B */
#define RZA2M_DMA_RS_TGIB_6 25U
/** MTU channel 6, compare match/input capture C */
#define RZA2M_DMA_RS_TGIC_6 26U
/** MTU channel 6, compare match/input capture D */
#define RZA2M_DMA_RS_TGID_6 27U

/** MTU channel 7, compare match/input capture A */
#define RZA2M_DMA_RS_TGIA_7 28U
/** MTU channel 7, compare match/input capture B */
#define RZA2M_DMA_RS_TGIB_7 29U
/** MTU channel 7, compare match/input capture C */
#define RZA2M_DMA_RS_TGIC_7 30U
/** MTU channel 7, compare match/input capture D */
#define RZA2M_DMA_RS_TGID_7 31U
/** MTU channel 7, overflow/underflow interrupt of TCNT */
#define RZA2M_DMA_RS_TCIV_7 32U

/** MTU channel 8, compare match/input capture A */
#define RZA2M_DMA_RS_TGIA_8 33U
/** MTU channel 8, compare match/input capture B */
#define RZA2M_DMA_RS_TGIB_8 34U
/** MTU channel 8, compare match/input capture C */
#define RZA2M_DMA_RS_TGIC_8 35U
/** MTU channel 8, compare match/input capture D */
#define RZA2M_DMA_RS_TGID_8 36U

/** GPT channel 0, compare match/input capture A */
#define RZA2M_DMA_RS_CCMPA_0  37U
/** GPT channel 0, compare match/input capture B */
#define RZA2M_DMA_RS_CCMPB_0  38U
/** GPT channel 0, compare match C */
#define RZA2M_DMA_RS_CMPC_0   39U
/** GPT channel 0, compare match D */
#define RZA2M_DMA_RS_CMPD_0   40U
/** GPT channel 0, compare match E */
#define RZA2M_DMA_RS_CMPE_0   41U
/** GPT channel 0, compare match F */
#define RZA2M_DMA_RS_CMPF_0   42U
/** GPT channel 0, A/D conversion start A */
#define RZA2M_DMA_RS_ADTRGA_0 43U
/** GPT channel 0, A/D conversion start B */
#define RZA2M_DMA_RS_ADTRGB_0 44U
/** GPT channel 0, overflow */
#define RZA2M_DMA_RS_OVF_0    45U
/** GPT channel 0, underflow */
#define RZA2M_DMA_RS_UNF_0    46U

/** GPT channel 1, compare match/input capture A */
#define RZA2M_DMA_RS_CCMPA_1  47U
/** GPT channel 1, compare match/input capture B */
#define RZA2M_DMA_RS_CCMPB_1  48U
/** GPT channel 1, compare match C */
#define RZA2M_DMA_RS_CMPC_1   49U
/** GPT channel 1, compare match D */
#define RZA2M_DMA_RS_CMPD_1   50U
/** GPT channel 1, compare match E */
#define RZA2M_DMA_RS_CMPE_1   51U
/** GPT channel 1, compare match F */
#define RZA2M_DMA_RS_CMPF_1   52U
/** GPT channel 1, A/D conversion start A */
#define RZA2M_DMA_RS_ADTRGA_1 53U
/** GPT channel 1, A/D conversion start B */
#define RZA2M_DMA_RS_ADTRGB_1 54U
/** GPT channel 1, overflow */
#define RZA2M_DMA_RS_OVF_1    55U
/** GPT channel 1, underflow */
#define RZA2M_DMA_RS_UNF_1    56U

/** GPT channel 2, compare match/input capture A */
#define RZA2M_DMA_RS_CCMPA_2  57U
/** GPT channel 2, compare match/input capture B */
#define RZA2M_DMA_RS_CCMPB_2  58U
/** GPT channel 2, compare match C */
#define RZA2M_DMA_RS_CMPC_2   59U
/** GPT channel 2, compare match D */
#define RZA2M_DMA_RS_CMPD_2   60U
/** GPT channel 2, compare match E */
#define RZA2M_DMA_RS_CMPE_2   61U
/** GPT channel 2, compare match F */
#define RZA2M_DMA_RS_CMPF_2   62U
/** GPT channel 2, A/D conversion start A */
#define RZA2M_DMA_RS_ADTRGA_2 63U
/** GPT channel 2, A/D conversion start B */
#define RZA2M_DMA_RS_ADTRGB_2 64U
/** GPT channel 2, overflow */
#define RZA2M_DMA_RS_OVF_2    65U
/** GPT channel 2, underflow */
#define RZA2M_DMA_RS_UNF_2    66U

/** GPT channel 3, compare match/input capture A */
#define RZA2M_DMA_RS_CCMPA_3  67U
/** GPT channel 3, compare match/input capture B */
#define RZA2M_DMA_RS_CCMPB_3  68U
/** GPT channel 3, compare match C */
#define RZA2M_DMA_RS_CMPC_3   69U
/** GPT channel 3, compare match D */
#define RZA2M_DMA_RS_CMPD_3   70U
/** GPT channel 3, compare match E */
#define RZA2M_DMA_RS_CMPE_3   71U
/** GPT channel 3, compare match F */
#define RZA2M_DMA_RS_CMPF_3   72U
/** GPT channel 3, A/D conversion start A */
#define RZA2M_DMA_RS_ADTRGA_3 73U
/** GPT channel 3, A/D conversion start B */
#define RZA2M_DMA_RS_ADTRGB_3 74U
/** GPT channel 3, overflow */
#define RZA2M_DMA_RS_OVF_3    75U
/** GPT channel 3, underflow */
#define RZA2M_DMA_RS_UNF_3    76U

/** GPT channel 4, compare match/input capture A */
#define RZA2M_DMA_RS_CCMPA_4  77U
/** GPT channel 4, compare match/input capture B */
#define RZA2M_DMA_RS_CCMPB_4  78U
/** GPT channel 4, compare match C */
#define RZA2M_DMA_RS_CMPC_4   79U
/** GPT channel 4, compare match D */
#define RZA2M_DMA_RS_CMPD_4   80U
/** GPT channel 4, compare match E */
#define RZA2M_DMA_RS_CMPE_4   81U
/** GPT channel 4, compare match F */
#define RZA2M_DMA_RS_CMPF_4   82U
/** GPT channel 4, A/D conversion start A */
#define RZA2M_DMA_RS_ADTRGA_4 83U
/** GPT channel 4, A/D conversion start B */
#define RZA2M_DMA_RS_ADTRGB_4 84U
/** GPT channel 4, overflow */
#define RZA2M_DMA_RS_OVF_4    85U
/** GPT channel 4, underflow */
#define RZA2M_DMA_RS_UNF_4    86U

/** GPT channel 5, compare match/input capture A */
#define RZA2M_DMA_RS_CCMPA_5  87U
/** GPT channel 5, compare match/input capture B */
#define RZA2M_DMA_RS_CCMPB_5  88U
/** GPT channel 5, compare match C */
#define RZA2M_DMA_RS_CMPC_5   89U
/** GPT channel 5, compare match D */
#define RZA2M_DMA_RS_CMPD_5   90U
/** GPT channel 5, compare match E */
#define RZA2M_DMA_RS_CMPE_5   91U
/** GPT channel 5, compare match F */
#define RZA2M_DMA_RS_CMPF_5   92U
/** GPT channel 5, A/D conversion start A */
#define RZA2M_DMA_RS_ADTRGA_5 93U
/** GPT channel 5, A/D conversion start B */
#define RZA2M_DMA_RS_ADTRGB_5 94U
/** GPT channel 5, overflow */
#define RZA2M_DMA_RS_OVF_5    95U
/** GPT channel 5, underflow */
#define RZA2M_DMA_RS_UNF_5    96U

/** GPT channel 6, compare match/input capture A */
#define RZA2M_DMA_RS_CCMPA_6  97U
/** GPT channel 6, compare match/input capture B */
#define RZA2M_DMA_RS_CCMPB_6  98U
/** GPT channel 6, compare match C */
#define RZA2M_DMA_RS_CMPC_6   99U
/** GPT channel 6, compare match D */
#define RZA2M_DMA_RS_CMPD_6   100U
/** GPT channel 6, compare match E */
#define RZA2M_DMA_RS_CMPE_6   101U
/** GPT channel 6, compare match F */
#define RZA2M_DMA_RS_CMPF_6   102U
/** GPT channel 6, A/D conversion start A */
#define RZA2M_DMA_RS_ADTRGA_6 103U
/** GPT channel 6, A/D conversion start B */
#define RZA2M_DMA_RS_ADTRGB_6 104U
/** GPT channel 6, overflow */
#define RZA2M_DMA_RS_OVF_6    105U
/** GPT channel 6, underflow */
#define RZA2M_DMA_RS_UNF_6    106U

/** GPT channel 7, compare match/input capture A */
#define RZA2M_DMA_RS_CCMPA_7  107U
/** GPT channel 7, compare match/input capture B */
#define RZA2M_DMA_RS_CCMPB_7  108U
/** GPT channel 7, compare match C */
#define RZA2M_DMA_RS_CMPC_7   109U
/** GPT channel 7, compare match D */
#define RZA2M_DMA_RS_CMPD_7   110U
/** GPT channel 7, compare match E */
#define RZA2M_DMA_RS_CMPE_7   111U
/** GPT channel 7, compare match F */
#define RZA2M_DMA_RS_CMPF_7   112U
/** GPT channel 7, A/D conversion start A */
#define RZA2M_DMA_RS_ADTRGA_7 113U
/** GPT channel 7, A/D conversion start B */
#define RZA2M_DMA_RS_ADTRGB_7 114U
/** GPT channel 7, overflow */
#define RZA2M_DMA_RS_OVF_7    115U
/** GPT channel 7, underflow */
#define RZA2M_DMA_RS_UNF_7    116U

/** ADC scan end interrupt */
#define RZA2M_DMA_RS_S12ADI_0   117U
/** ADC group B scan end interrupt */
#define RZA2M_DMA_RS_S12GBADI_0 118U
/** ADC group C scan end interrupt */
#define RZA2M_DMA_RS_S12GCADI_0 119U

/** SSIF channel 0, DMA receive */
#define RZA2M_DMA_RS_INT_SSIF_DMA_RX_0 120U
/** SSIF channel 0, DMA transmit */
#define RZA2M_DMA_RS_INT_SSIF_DMA_TX_0 121U
/** SSIF channel 1, DMA receive */
#define RZA2M_DMA_RS_INT_SSIF_DMA_RX_1 122U
/** SSIF channel 1, DMA transmit */
#define RZA2M_DMA_RS_INT_SSIF_DMA_TX_1 123U
/** SSIF channel 2, DMA receive */
#define RZA2M_DMA_RS_INT_SSIF_DMA_RX_2 124U
/** SSIF channel 2, DMA transmit */
#define RZA2M_DMA_RS_INT_SSIF_DMA_TX_2 125U
/** SSIF channel 3, DMA receive */
#define RZA2M_DMA_RS_INT_SSIF_DMA_RX_3 126U
/** SSIF channel 3, DMA transmit */
#define RZA2M_DMA_RS_INT_SSIF_DMA_TX_3 127U

/** SPDIF transmit interrupt */
#define RZA2M_DMA_RS_SPDIFTXI 128U
/** SPDIF receive interrupt */
#define RZA2M_DMA_RS_SPDIFRXI 129U

/** RIIC channel 0, receive interrupt */
#define RZA2M_DMA_RS_INTRIIC_RI0 130U
/** RIIC channel 0, transmit interrupt */
#define RZA2M_DMA_RS_INTRIIC_TI0 131U
/** RIIC channel 1, receive interrupt */
#define RZA2M_DMA_RS_INTRIIC_RI1 132U
/** RIIC channel 1, transmit interrupt */
#define RZA2M_DMA_RS_INTRIIC_TI1 133U
/** RIIC channel 2, receive interrupt */
#define RZA2M_DMA_RS_INTRIIC_RI2 134U
/** RIIC channel 2, transmit interrupt */
#define RZA2M_DMA_RS_INTRIIC_TI2 135U
/** RIIC channel 3, receive interrupt */
#define RZA2M_DMA_RS_INTRIIC_RI3 136U
/** RIIC channel 3, transmit interrupt */
#define RZA2M_DMA_RS_INTRIIC_TI3 137U

/** SCIF channel 0, receive interrupt */
#define RZA2M_DMA_RS_RXI0 138U
/** SCIF channel 0, transmit interrupt */
#define RZA2M_DMA_RS_TXI0 139U
/** SCIF channel 1, receive interrupt */
#define RZA2M_DMA_RS_RXI1 140U
/** SCIF channel 1, transmit interrupt */
#define RZA2M_DMA_RS_TXI1 141U
/** SCIF channel 2, receive interrupt */
#define RZA2M_DMA_RS_RXI2 142U
/** SCIF channel 2, transmit interrupt */
#define RZA2M_DMA_RS_TXI2 143U
/** SCIF channel 3, receive interrupt */
#define RZA2M_DMA_RS_RXI3 144U
/** SCIF channel 3, transmit interrupt */
#define RZA2M_DMA_RS_TXI3 145U
/** SCIF channel 4, receive interrupt */
#define RZA2M_DMA_RS_RXI4 146U
/** SCIF channel 4, transmit interrupt */
#define RZA2M_DMA_RS_TXI4 147U

/** CAN, receive FIFO DMA channel 0 */
#define RZA2M_DMA_RS_RXF_DMA0 148U
/** CAN, receive FIFO DMA channel 1 */
#define RZA2M_DMA_RS_RXF_DMA1 149U
/** CAN, receive FIFO DMA channel 2 */
#define RZA2M_DMA_RS_RXF_DMA2 150U
/** CAN, receive FIFO DMA channel 3 */
#define RZA2M_DMA_RS_RXF_DMA3 151U
/** CAN, receive FIFO DMA channel 4 */
#define RZA2M_DMA_RS_RXF_DMA4 152U
/** CAN, receive FIFO DMA channel 5 */
#define RZA2M_DMA_RS_RXF_DMA5 153U
/** CAN, receive FIFO DMA channel 6 */
#define RZA2M_DMA_RS_RXF_DMA6 154U
/** CAN, receive FIFO DMA channel 7 */
#define RZA2M_DMA_RS_RXF_DMA7 155U
/** CAN, common FIFO DMA channel 0 */
#define RZA2M_DMA_RS_COM_DMA0 156U
/** CAN, common FIFO DMA channel 1 */
#define RZA2M_DMA_RS_COM_DMA1 157U

/** RSPI channel 0, receive interrupt */
#define RZA2M_DMA_RS_SPRI0 158U
/** RSPI channel 0, transmit interrupt */
#define RZA2M_DMA_RS_SPTI0 159U
/** RSPI channel 1, receive interrupt */
#define RZA2M_DMA_RS_SPRI1 160U
/** RSPI channel 1, transmit interrupt */
#define RZA2M_DMA_RS_SPTI1 161U
/** RSPI channel 2, receive interrupt */
#define RZA2M_DMA_RS_SPRI2 162U
/** RSPI channel 2, transmit interrupt */
#define RZA2M_DMA_RS_SPTI2 163U

/** SCI channel 0, receive interrupt */
#define RZA2M_DMA_RS_SCI_RXI0 164U
/** SCI channel 0, transmit interrupt */
#define RZA2M_DMA_RS_SCI_TXI0 165U
/** SCI channel 1, receive interrupt */
#define RZA2M_DMA_RS_SCI_RXI1 166U
/** SCI channel 1, transmit interrupt */
#define RZA2M_DMA_RS_SCI_TXI1 167U

/** Ethernet MAC controller IPLS */
#define RZA2M_DMA_RS_IPLS 168U

/** DRP Tile 0 Programmable Almost Full */
#define RZA2M_DMA_RS_TILE_0_PAFI 169U
/** DRP Tile 0 Programmable Almost Empty */
#define RZA2M_DMA_RS_TILE_0_PAEI 170U
/** DRP Tile 1 Programmable Almost Full */
#define RZA2M_DMA_RS_TILE_1_PAFI 171U
/** DRP Tile 1 Programmable Almost Empty */
#define RZA2M_DMA_RS_TILE_1_PAEI 172U
/** DRP Tile 2 Programmable Almost Full */
#define RZA2M_DMA_RS_TILE_2_PAFI 173U
/** DRP Tile 2 Programmable Almost Empty */
#define RZA2M_DMA_RS_TILE_2_PAEI 174U
/** DRP Tile 3 Programmable Almost Full */
#define RZA2M_DMA_RS_TILE_3_PAFI 175U
/** DRP Tile 3 Programmable Almost Empty */
#define RZA2M_DMA_RS_TILE_3_PAEI 176U
/** DRP Tile 4 Programmable Almost Full */
#define RZA2M_DMA_RS_TILE_4_PAFI 177U
/** DRP Tile 4 Programmable Almost Empty */
#define RZA2M_DMA_RS_TILE_4_PAEI 178U
/** DRP Tile 5 Programmable Almost Full */
#define RZA2M_DMA_RS_TILE_5_PAFI 179U
/** DRP Tile 5 Programmable Almost Empty */
#define RZA2M_DMA_RS_TILE_5_PAEI 180U

/** External DMA request */
#define RZA2M_DMA_RS_DREQ0 181U

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_DMA_RENESAS_RZA2M_H_ */
