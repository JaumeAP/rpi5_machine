/*
 * QTest for the RP1 peripheral controller, on the raspi5b machine
 *
 * Copyright (c) 2026 A7om
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * pcie2-preinit=on starts the machine with the RP1 enumerated as the Pi 5's
 * firmware leaves it, so the tests reach it without setting up PCIe.
 */

#include "qemu/osdep.h"
#include <sys/socket.h>
#include <sys/un.h>
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/units.h"
#include "libqtest.h"
#include "qobject/qdict.h"

#define MACHINE                 "-machine raspi5b,pcie2-preinit=on -m 1G"

/* PCI 0 as the CPU sees it; the BARs as the firmware places them */
#define RP1_PERIPH              0x1f00000000ULL
#define RP1_SRAM                (RP1_PERIPH + 0x400000)
#define RP1_MSIX_TABLE          (RP1_PERIPH + 0x410000)
#define RP1_MSIX_PBA            (RP1_MSIX_TABLE + 0x2000)
/* RAM as the RP1 sees it */
#define PCI_RAM                 0x1000000000ULL

/* PCIe2's root complex, for the RP1's configuration space */
#define PCIE2                   0x1000120000ULL
#define PCIE_CTRL               0x4064
#define PCIE_CTRL_PERSTB        BIT(2)
#define PCIE_BAR_LO(n)          (0x402c + 8 * ((n) - 1))
#define PCIE_REMAP_LO(n)        (0x40ac + 8 * ((n) - 1))
#define PCIE_REMAP_ACCESS_EN    BIT(0)
#define PCIE_EXT_CFG_DATA       0x8000
#define PCIE_EXT_CFG_INDEX      0x9000

/* PCIE_CFG: the plain registers, and Linux's SET and CLR aliases */
#define PCIE_CFG                (RP1_PERIPH + 0x108000)
#define PCIE_CONTROL            0x004
#define MSIX_CFG(n)             (0x008 + 4 * (n))
#define MSIX_CFG_ENABLE         BIT(0)
#define MSIX_CFG_TEST           BIT(1)
#define MSIX_CFG_IACK           BIT(2)
#define MSIX_CFG_IACK_EN        BIT(3)
#define INTSTATL                0x108
#define LINUX_SET               0x800
#define LINUX_CLR               0xc00
/* The datasheet's aliases */
#define ATOMIC_XOR              0x1000
#define ATOMIC_SET              0x2000
#define ATOMIC_CLR              0x3000

#define MSIX_CAP                0xb0
#define MSG_ADDR                0x100000    /* where vectors write, in RAM */
#define MSG_DATA                0x52503100

/* Clocks: a generator's CTRL, DIV_INT, DIV_FRAC and SEL; a PLL's registers */
#define CLOCKS                  (RP1_PERIPH + 0x18000)
#define CLK_SYS                 0x14
#define CLK_UART                0x54
#define CLK_PWM0                0x74
#define VIDEO_CLK_DPI           0x4010
#define PLL_SYS                 0x8000
#define PLL_AUDIO               0xc000
#define PLL_VIDEO               0x10000
#define PLL_CS                  0x00
#define PLL_PWR                 0x04
#define PLL_FBDIV_INT           0x08
#define PLL_PRIM                0x10
#define PLL_SEC                 0x14
#define PLL_TERN                0x18

/* GPIO: of bank 0, except where a test uses another */
#define IO_BANK                 (RP1_PERIPH + 0xd0000)
#define SYS_RIO                 (RP1_PERIPH + 0xe0000)
#define PADS                    (RP1_PERIPH + 0xf0000)
#define GPIO_STATUS(n)          (IO_BANK + 8 * (n))
#define GPIO_CTRL(n)            (IO_BANK + 8 * (n) + 4)
#define GPIO_PCIE_INTE          (IO_BANK + 0x11c)
#define GPIO_PCIE_INTF          (IO_BANK + 0x120)
#define GPIO_PCIE_INTS          (IO_BANK + 0x124)
#define RIO_OUT                 (SYS_RIO + 0x0)
#define RIO_OE                  (SYS_RIO + 0x4)
#define RIO_IN                  (SYS_RIO + 0x8)
#define PAD(n)                  (PADS + 4 + 4 * (n))
#define PAD_IE                  BIT(6)
#define PAD_PULL_UP             BIT(3)
#define PAD_PULL_DOWN           BIT(2)
#define CTRL_RESET              0x9f
#define CTRL_IRQRESET           BIT(28)
#define FUNC_RIO                5
#define EDGE_LOW                BIT(20)
#define EDGE_HIGH               BIT(21)
#define LEVEL_LOW               BIT(22)
#define LEVEL_HIGH              BIT(23)
#define GPIO_PATH               "/machine/rp1/gpio"

/* The ADC */
#define ADC                     (RP1_PERIPH + 0xc8000)
#define ADC_IRQ                 52
#define ADC_CS                  (ADC + 0x00)
#define ADC_CS_EN               BIT(0)
#define ADC_CS_TS_EN            BIT(1)
#define ADC_CS_START_ONCE       BIT(2)
#define ADC_CS_START_MANY       BIT(3)
#define ADC_CS_READY            BIT(8)
#define ADC_CS_AINSEL(n)        ((n) << 12)
#define ADC_CS_RROBIN(mask)     ((mask) << 16)
#define ADC_RESULT              (ADC + 0x04)
#define ADC_FCS                 (ADC + 0x08)
#define ADC_FCS_EN              BIT(0)
#define ADC_FCS_SHIFT           BIT(1)
#define ADC_FCS_EMPTY           BIT(8)
#define ADC_FCS_FULL            BIT(9)
#define ADC_FCS_UNDER           BIT(10)
#define ADC_FCS_OVER            BIT(11)
#define ADC_FCS_LEVEL(n)        ((n) << 16)
#define ADC_FCS_THRESH(n)       ((n) << 24)
#define ADC_FIFO                (ADC + 0x0c)
#define ADC_DIV                 (ADC + 0x10)
#define ADC_INTR                (ADC + 0x14)
#define ADC_INTE                (ADC + 0x18)
#define ADC_INTF                (ADC + 0x1c)
#define ADC_INTS                (ADC + 0x20)
#define ADC_PATH                "/machine/rp1/adc"

/* PWM */
#define PWM(n)                  (RP1_PERIPH + 0x98000 + 0x4000 * (n))
#define PWM_GLOBAL_CTRL         0x00
#define PWM_SET_UPDATE          BIT(31)
#define PWM_FIFO_CTRL           0x04
#define PWM_COMMON_RANGE        0x08
#define PWM_COMMON_DUTY         0x0c
#define PWM_CHAN_CTRL(n)        (0x14 + 16 * (n))
#define PWM_CHAN_RANGE(n)       (0x18 + 16 * (n))
#define PWM_CHAN_PHASE(n)       (0x1c + 16 * (n))
#define PWM_CHAN_DUTY(n)        (0x20 + 16 * (n))
#define PWM_INTR                0x54
#define PWM_INTE                0x58
#define PWM_INTF                0x5c
#define PWM_INTS                0x60

/* SDIO: a host, and the clock generator in its configuration block */
#define SDIO(n)                 (RP1_PERIPH + 0x180000 + 0x4000 * (n))
#define SDIO_IRQ(n)             (17 + (n))
#define SDHC_PRNSTS             0x24
#define SDHC_CMDREG             0x0e
#define SDHC_CLKCON             0x2c
#define SDHC_NORINTSTS          0x30
#define SDHC_NORINTSTSEN        0x34
#define SDHC_NORINTSIGEN        0x38
#define SDHC_CAPAREG            0x40
#define SDIO_CFG(n)             (RP1_PERIPH + 0xb0000 + 0x4000 * (n))
#define SDIO_CFG_MODE           0x04
#define SDIO_CFG_LOCAL          0x0c
#define SDIO_CFG_USE_LOCAL      0x10
#define SDIO_CFG_RX_DELAY       0x18
#define SDIO_CFG_NDIV           0x1c
#define SDIO_CFG_CS             0x20

/* A PL011 */
#define UART(n)                 (RP1_PERIPH + 0x30000 + 0x4000 * (n))
#define UART_DR                 0x00
#define UART_LCRH               0x2c
#define UART_CR                 0x30
#define UART_IMSC               0x38
#define UART_ICR                0x44
#define UART_RXIM               BIT(4)

/* An I2C controller: a DesignWare APB I2C */
#define I2C(n)                  (RP1_PERIPH + 0x70000 + 0x4000 * (n))
#define I2C_IRQ(n)              (7 + (n))
#define IC_CON                  0x00
#define IC_CON_MASTER           BIT(0)
#define IC_CON_RESTART_EN       BIT(5)
#define IC_CON_SLAVE_DISABLE    BIT(6)
#define IC_TAR                  0x04
#define IC_DATA_CMD             0x10
#define CMD_READ                BIT(8)
#define CMD_STOP                BIT(9)
#define CMD_RESTART             BIT(10)
#define IC_INTR_MASK            0x30
#define IC_RAW_INTR_STAT        0x34
#define INTR_RX_FULL            BIT(2)
#define INTR_TX_EMPTY           BIT(4)
#define INTR_TX_ABRT            BIT(6)
#define INTR_STOP_DET           BIT(9)
#define IC_RX_TL                0x38
#define IC_CLR_TX_ABRT          0x54
#define IC_CLR_STOP_DET         0x60
#define IC_ENABLE               0x6c
#define IC_STATUS               0x70
#define STATUS_IDLE             (BIT(2) | BIT(1))
#define STATUS_RFNE             BIT(3)
#define STATUS_RFF              BIT(4)
#define STATUS_ACTIVE           (BIT(5) | BIT(0))
#define IC_RXFLR                0x78
#define IC_TX_ABRT_SOURCE       0x80
#define IC_COMP_PARAM_1         0xf4
#define IC_COMP_VERSION         0xf8
#define IC_COMP_TYPE            0xfc
#define EEPROM_ADDR             0x50

/* An SPI controller: a DesignWare APB SSI */
#define SPI0                    (RP1_PERIPH + 0x50000)
#define SPI1                    (RP1_PERIPH + 0x54000)
#define SPI6                    (RP1_PERIPH + 0x68000)
#define SPI8                    (RP1_PERIPH + 0x4c000)
#define SPI0_IRQ                19
#define SSI_CTRLR0              0x00
#define CTRLR0_TMOD(mode)       ((mode) << 8)
#define CTRLR0_SRL              BIT(11)
#define CTRLR0_DFS(bits)        (((bits) - 1) << 16)
#define TX_ONLY                 1
#define RX_ONLY                 2
#define EEPROM_READ             3
#define SSI_CTRLR1              0x04
#define SSI_SSIENR              0x08
#define SSI_SER                 0x10
#define SSI_BAUDR               0x14
#define SSI_TXFTLR              0x18
#define SSI_RXFTLR              0x1c
#define SSI_TXFLR               0x20
#define SSI_RXFLR               0x24
#define SSI_SR                  0x28
#define SR_BUSY                 BIT(0)
#define SR_TFNF                 BIT(1)
#define SR_TFE                  BIT(2)
#define SR_RFNE                 BIT(3)
#define SR_RFF                  BIT(4)
#define SSI_IMR                 0x2c
#define SSI_RISR                0x34
#define RISR_TXE                BIT(0)
#define RISR_TXO                BIT(1)
#define RISR_RXU                BIT(2)
#define RISR_RXO                BIT(3)
#define RISR_RXF                BIT(4)
#define SSI_ICR                 0x48
#define SSI_VERSION_ID          0x5c
#define SSI_DR                  0x60
#define SPI_CE0                 8           /* the pin of its chip select 0 */
/* The flash the tests use, and its commands */
#define FLASH                   " -device w25q80bl,bus=rp1-spi0,cs=0"
#define FLASH_ID                0xef4014
#define FLASH_READ_ID           0x9f
#define FLASH_WRITE_ENABLE      0x06
#define FLASH_PROGRAM           0x02
#define FLASH_READ              0x03

/* The Ethernet MAC, and the frames the tests exchange with it */
#define GEM                     (RP1_PERIPH + 0x100000)
#define GEM_IRQ                 6
#define GEM_NWCTRL              0x000
#define NWCTRL_RX               BIT(2)
#define NWCTRL_TX               BIT(3)
#define NWCTRL_MDIO             BIT(4)
#define NWCTRL_TX_START         BIT(9)
#define GEM_NWCFG               0x004
#define NWCFG_FCS_REMOVE        BIT(17)
#define GEM_DMACFG              0x010
#define DMACFG_RX_BUF(size)     ((size) / 64 << 16)
#define DMACFG_ADDR_64          BIT(30)
#define GEM_RXQBASE             0x018
#define GEM_TXQBASE             0x01c
#define GEM_ISR                 0x024
#define GEM_IER                 0x028
#define GEM_INT_RX              BIT(1)
#define GEM_INT_TX              BIT(7)
#define GEM_PHYMNTNC            0x034
#define GEM_SPADDR1LO           0x088
#define GEM_SPADDR1HI           0x08c
#define GEM_MODID               0x0fc
#define GEM_TISUBN              0x1bc
#define GEM_TSH                 0x1c0
#define GEM_TSL                 0x1d0
#define GEM_TN                  0x1d4
#define GEM_TA                  0x1d8
#define GEM_TI                  0x1dc
#define GEM_DCFG5               0x290
#define DCFG5_TSU               BIT(8)
#define GEM_TXBDCTRL            0x4cc
#define GEM_RXBDCTRL            0x4d0
#define TSMODE_PTP_EVENT        (1 << 4)
#define TSMODE_ALL              (3 << 4)
#define DMACFG_TX_EXT           BIT(29)
#define DMACFG_RX_EXT           BIT(28)
#define TX_DESC_TS_VALID        BIT(23)
#define RX_DESC_TS_VALID        BIT(2)
#define GEM_TBQPH               0x4c8
#define GEM_RBQPH               0x4d4
#define TX_DESC_USED            BIT(31)
#define TX_DESC_WRAP            BIT(30)
#define TX_DESC_LAST            BIT(15)
#define RX_DESC_WRAP            BIT(1)
#define RX_DESC_USED            BIT(0)
#define RX_DESC_WHOLE_FRAME     (BIT(15) | BIT(14))
#define PHY_ADDR                1
#define ETH_TX_RING             0x200000
#define ETH_TX_BUF              0x201000
#define ETH_RX_RING             0x202000
#define ETH_RX_BUF              0x203000
#define ETH_LEN                 64
/* The RP1's SRAM, as its bus masters see it */
#define BUS_SRAM                0xc020000000ULL

/* A USB host controller: xHCI, with the DWC3's own registers above it */
#define USB(n)                  (RP1_PERIPH + 0x200000 + 0x100000 * (n))
#define USB_IRQ(n)              (31 + 5 * (n))
#define XHCI_CAPLENGTH          0x00
#define XHCI_HCSPARAMS1         0x04
#define XHCI_DBOFF              0x14
#define XHCI_RTSOFF             0x18
#define XHCI_USBCMD             0x00
#define USBCMD_RS               BIT(0)
#define USBCMD_INTE             BIT(2)
#define XHCI_CRCR               0x18
#define XHCI_DCBAAP             0x30
#define XHCI_CONFIG             0x38
#define XHCI_PORTSC(port)       (0x400 + 0x10 * ((port) - 1))
#define PORTSC_CCS              BIT(0)
#define PORTSC_PR               BIT(4)
#define PORTSC_PP               BIT(9)
#define XHCI_IMAN(v)            (0x20 + 0x20 * (v))
#define IMAN_IP                 BIT(0)
#define IMAN_IE                 BIT(1)
#define XHCI_ERSTSZ(v)          (0x28 + 0x20 * (v))
#define XHCI_ERSTBA(v)          (0x30 + 0x20 * (v))
#define XHCI_ERDP(v)            (0x38 + 0x20 * (v))
#define ERDP_EHB                BIT(3)
#define DWC3_GSNPSID            0xc120
#define TRB_C                   BIT(0)
#define TRB_IOC                 BIT(5)
#define TRB_IDT                 BIT(6)
#define TRB_DIR_IN              BIT(16)
#define TRB_TYPE(type)          ((type) << 10)
#define TRB_SETUP               TRB_TYPE(2)
#define TRB_DATA                TRB_TYPE(3)
#define TRB_STATUS              TRB_TYPE(4)
#define TRB_ENABLE_SLOT         TRB_TYPE(9)
#define TRB_ADDRESS_DEVICE      TRB_TYPE(11)
#define TRB_TRANSFER_EVENT      TRB_TYPE(32)
#define TRB_COMMAND_EVENT       TRB_TYPE(33)
#define TRB_TYPE_MASK           TRB_TYPE(0x3f)
#define TRB_SUCCESS             (1 << 24)
#define XHCI_RING_TRBS          64
/* What the test gives the controller in RAM, a page each */
#define USB_DCBAA               0x300000
#define USB_ERST(v)             (0x301000 + 0x100 * (v))
#define USB_CMD_RING            0x302000
#define USB_EVENT_RING(v)       (0x303000 + 0x1000 * (v))
#define USB_INPUT_CTX           0x307000
#define USB_DEVICE_CTX          0x308000
#define USB_EP0_RING            0x309000
#define USB_BUF                 0x30a000

static uint32_t cfg_readl(QTestState *qts, uint32_t reg)
{
    qtest_writel(qts, PCIE2 + PCIE_EXT_CFG_INDEX, 1 << 20);
    return qtest_readl(qts, PCIE2 + PCIE_EXT_CFG_DATA + reg);
}

static void cfg_writel(QTestState *qts, uint32_t reg, uint32_t val)
{
    qtest_writel(qts, PCIE2 + PCIE_EXT_CFG_INDEX, 1 << 20);
    qtest_writel(qts, PCIE2 + PCIE_EXT_CFG_DATA + reg, val);
}

static uint32_t pcie_cfg_readl(QTestState *qts, uint32_t reg)
{
    return qtest_readl(qts, PCIE_CFG + reg);
}

static void pcie_cfg_writel(QTestState *qts, uint32_t reg, uint32_t val)
{
    qtest_writel(qts, PCIE_CFG + reg, val);
}

/* Enable MSI-X, with vector @n writing MSG_DATA | n to its word at MSG_ADDR */
static void msix_setup(QTestState *qts, int n)
{
    uint64_t entry = RP1_MSIX_TABLE + 16 * n;

    qtest_writel(qts, entry, (uint32_t)(PCI_RAM + MSG_ADDR + 4 * n));
    qtest_writel(qts, entry + 4, PCI_RAM >> 32);
    qtest_writel(qts, entry + 8, MSG_DATA | n);
    qtest_writel(qts, entry + 12, 0);
    cfg_writel(qts, MSIX_CAP, cfg_readl(qts, MSIX_CAP) | BIT(31));
}

/* Whether vector @n has sent a message since the last call */
static bool msix_fired(QTestState *qts, int n)
{
    uint32_t data = qtest_readl(qts, MSG_ADDR + 4 * n);

    g_assert(data == 0 || data == (MSG_DATA | n));
    qtest_writel(qts, MSG_ADDR + 4 * n, 0);
    return data != 0;
}

static void set_line(QTestState *qts, int n, int level)
{
    qtest_set_irq_in(qts, "/machine/rp1", NULL, n, level);
}

/* The configuration space lspci shows on a Raspberry Pi 5 */
static void test_config(void)
{
    QTestState *qts = qtest_init(MACHINE);

    g_assert_cmphex(cfg_readl(qts, 0x00), ==, 0x00011de4);
    g_assert_cmphex(cfg_readl(qts, 0x08), ==, 0x02000002);
    /* The BARs, as the firmware sets them, all 32-bit memory */
    g_assert_cmphex(cfg_readl(qts, 0x10), ==, 0x00410000);
    g_assert_cmphex(cfg_readl(qts, 0x14), ==, 0x00000000);
    g_assert_cmphex(cfg_readl(qts, 0x18), ==, 0x00400000);
    g_assert_cmphex(cfg_readl(qts, 0x2c), ==, 0);
    g_assert_cmphex(cfg_readl(qts, 0x3c) & 0xff00, ==, 0x0100);

    /* Power management, PCI Express, MSI-X with 61 vectors, AER */
    g_assert_cmphex(cfg_readl(qts, 0x34) & 0xff, ==, 0xb0);
    g_assert_cmphex(cfg_readl(qts, 0xb0), ==, 0x003c7011);
    g_assert_cmphex(cfg_readl(qts, 0xb4), ==, 0x00000000);
    g_assert_cmphex(cfg_readl(qts, 0xb8), ==, 0x00002000);
    g_assert_cmphex(cfg_readl(qts, 0x70), ==, 0x00024010);
    g_assert_cmphex(cfg_readl(qts, 0x74), ==, 0x00008fc1);
    g_assert_cmphex(cfg_readl(qts, 0x7c), ==, 0x0040cc42);
    g_assert_cmphex(cfg_readl(qts, 0x40), ==, 0xdbc30001);
    g_assert_cmphex(cfg_readl(qts, 0x100), ==, 0x00020001);

    /* Their sizes */
    cfg_writel(qts, 0x10, UINT32_MAX);
    g_assert_cmphex(cfg_readl(qts, 0x10), ==, 0xffffc000);
    cfg_writel(qts, 0x14, UINT32_MAX);
    g_assert_cmphex(cfg_readl(qts, 0x14), ==, 0xffc00000);
    cfg_writel(qts, 0x18, UINT32_MAX);
    g_assert_cmphex(cfg_readl(qts, 0x18), ==, 0xffff0000);
    qtest_quit(qts);
}

static void test_map(void)
{
    QTestState *qts = qtest_init(MACHINE);

    g_assert_cmphex(qtest_readl(qts, RP1_PERIPH), ==, 0x20001927);
    g_assert_cmphex(qtest_readl(qts, RP1_PERIPH + 4), ==, BIT(1));
    qtest_writel(qts, RP1_PERIPH, 0);
    g_assert_cmphex(qtest_readl(qts, RP1_PERIPH + ATOMIC_SET), ==,
                    0x20001927);

    /* The first and last words of the SRAM, which has no aliases */
    qtest_writel(qts, RP1_SRAM, 0x01234567);
    qtest_writel(qts, RP1_SRAM + 0xfffc, 0x89abcdef);
    g_assert_cmphex(qtest_readl(qts, RP1_SRAM), ==, 0x01234567);
    g_assert_cmphex(qtest_readl(qts, RP1_SRAM + 0xfffc), ==, 0x89abcdef);

    /* A block without a model reads as zero */
    g_assert_cmphex(qtest_readl(qts, RP1_PERIPH + 0x10000), ==, 0);
    qtest_quit(qts);
}

static void test_pcie_cfg(void)
{
    QTestState *qts = qtest_init(MACHINE);

    g_assert_cmphex(pcie_cfg_readl(qts, PCIE_CONTROL), ==, BIT(2));
    for (int n = 0; n < 64; n++) {
        g_assert_cmphex(pcie_cfg_readl(qts, MSIX_CFG(n)), ==, 0);
    }

    /* Only the defined bits stay; IACK clears itself */
    pcie_cfg_writel(qts, MSIX_CFG(63), UINT32_MAX);
    g_assert_cmphex(pcie_cfg_readl(qts, MSIX_CFG(63)), ==, 0x0007700b);

    /* Linux's aliases, then the datasheet's */
    pcie_cfg_writel(qts, LINUX_CLR + MSIX_CFG(63), 0x00077003);
    g_assert_cmphex(pcie_cfg_readl(qts, MSIX_CFG(63)), ==, MSIX_CFG_IACK_EN);
    pcie_cfg_writel(qts, LINUX_SET + MSIX_CFG(63), MSIX_CFG_ENABLE);
    g_assert_cmphex(pcie_cfg_readl(qts, MSIX_CFG(63)), ==,
                    MSIX_CFG_IACK_EN | MSIX_CFG_ENABLE);
    pcie_cfg_writel(qts, ATOMIC_XOR + MSIX_CFG(63), 0x1009);
    g_assert_cmphex(pcie_cfg_readl(qts, MSIX_CFG(63)), ==, 0x1000);
    pcie_cfg_writel(qts, ATOMIC_SET + MSIX_CFG(63), 0x2000);
    g_assert_cmphex(pcie_cfg_readl(qts, MSIX_CFG(63)), ==, 0x3000);
    pcie_cfg_writel(qts, ATOMIC_CLR + MSIX_CFG(63), 0x1000);
    g_assert_cmphex(pcie_cfg_readl(qts, MSIX_CFG(63)), ==, 0x2000);
    qtest_quit(qts);
}

/* Every vector sends one message for each rise, and only when enabled */
static void test_msix_edge(void)
{
    QTestState *qts = qtest_init(MACHINE);

    for (int n = 0; n < 61; n++) {
        msix_setup(qts, n);
        set_line(qts, n, 1);
        g_assert_cmphex(qtest_readq(qts, PCIE_CFG + INTSTATL), ==,
                        BIT_ULL(n));
        g_assert_false(msix_fired(qts, n));
        set_line(qts, n, 0);
        pcie_cfg_writel(qts, LINUX_SET + MSIX_CFG(n), MSIX_CFG_ENABLE);
        g_assert_false(msix_fired(qts, n));

        set_line(qts, n, 1);
        g_assert_true(msix_fired(qts, n));
        set_line(qts, n, 1);
        g_assert_false(msix_fired(qts, n));
        set_line(qts, n, 0);
        g_assert_false(msix_fired(qts, n));
        set_line(qts, n, 1);
        g_assert_true(msix_fired(qts, n));
        set_line(qts, n, 0);
    }

    /* Vectors 61 to 63 have registers but no MSI-X table entry */
    pcie_cfg_writel(qts, MSIX_CFG(63), MSIX_CFG_ENABLE | MSIX_CFG_TEST);
    g_assert_cmphex(pcie_cfg_readl(qts, MSIX_CFG(63)), ==,
                    MSIX_CFG_ENABLE | MSIX_CFG_TEST);
    qtest_quit(qts);
}

/*
 * With IACK_EN a message masks the interrupt until IACK, which sends
 * another if it is still high
 */
static void test_msix_level(void)
{
    QTestState *qts = qtest_init(MACHINE);
    const int n = 25;

    msix_setup(qts, n);
    pcie_cfg_writel(qts, LINUX_SET + MSIX_CFG(n), MSIX_CFG_IACK_EN);
    pcie_cfg_writel(qts, LINUX_SET + MSIX_CFG(n), MSIX_CFG_ENABLE);

    set_line(qts, n, 1);
    g_assert_true(msix_fired(qts, n));
    set_line(qts, n, 0);
    set_line(qts, n, 1);
    g_assert_false(msix_fired(qts, n));
    pcie_cfg_writel(qts, LINUX_SET + MSIX_CFG(n), MSIX_CFG_IACK);
    g_assert_true(msix_fired(qts, n));
    pcie_cfg_writel(qts, LINUX_SET + MSIX_CFG(n), MSIX_CFG_IACK);
    g_assert_true(msix_fired(qts, n));

    /* Acknowledged while low, the next rise sends one */
    set_line(qts, n, 0);
    pcie_cfg_writel(qts, LINUX_SET + MSIX_CFG(n), MSIX_CFG_IACK);
    g_assert_false(msix_fired(qts, n));
    set_line(qts, n, 1);
    g_assert_true(msix_fired(qts, n));

    /* TEST stands in for the line */
    set_line(qts, n, 0);
    pcie_cfg_writel(qts, LINUX_SET + MSIX_CFG(n), MSIX_CFG_IACK);
    g_assert_false(msix_fired(qts, n));
    pcie_cfg_writel(qts, LINUX_SET + MSIX_CFG(n), MSIX_CFG_TEST);
    g_assert_true(msix_fired(qts, n));
    g_assert_cmphex(pcie_cfg_readl(qts, INTSTATL), ==, 0);
    qtest_quit(qts);
}

/* A vector masked in the MSI-X table is pending until it is unmasked */
static void test_msix_pending(void)
{
    QTestState *qts = qtest_init(MACHINE);
    const int n = 40;

    msix_setup(qts, n);
    qtest_writel(qts, RP1_MSIX_TABLE + 16 * n + 12, 1);
    pcie_cfg_writel(qts, LINUX_SET + MSIX_CFG(n), MSIX_CFG_ENABLE);
    set_line(qts, n, 1);
    g_assert_false(msix_fired(qts, n));
    g_assert_cmphex(qtest_readl(qts, RP1_MSIX_PBA + 4), ==, BIT(n - 32));
    qtest_writel(qts, RP1_MSIX_TABLE + 16 * n + 12, 0);
    g_assert_true(msix_fired(qts, n));
    g_assert_cmphex(qtest_readl(qts, RP1_MSIX_PBA + 4), ==, 0);
    qtest_quit(qts);
}

/* PERST# resets the RP1, a system reset enumerates it again */
static void test_reset(void)
{
    QTestState *qts = qtest_init(MACHINE);

    pcie_cfg_writel(qts, MSIX_CFG(3), MSIX_CFG_ENABLE);
    qtest_writel(qts, PCIE2 + PCIE_CTRL, 0);
    qtest_writel(qts, PCIE2 + PCIE_CTRL, PCIE_CTRL_PERSTB);
    g_assert_cmphex(cfg_readl(qts, 0x00), ==, 0x00011de4);
    g_assert_cmphex(cfg_readl(qts, 0x04) & 0xffff, ==, 0);
    g_assert_cmphex(cfg_readl(qts, 0x18), ==, 0);
    cfg_writel(qts, 0x18, 0x400000);
    cfg_writel(qts, 0x04, 0x6);
    g_assert_cmphex(pcie_cfg_readl(qts, MSIX_CFG(3)), ==, 0);

    pcie_cfg_writel(qts, MSIX_CFG(3), MSIX_CFG_ENABLE);
    qtest_system_reset(qts);
    g_assert_cmphex(qtest_readl(qts, RP1_PERIPH), ==, 0x20001927);
    g_assert_cmphex(pcie_cfg_readl(qts, MSIX_CFG(3)), ==, 0);
    qtest_quit(qts);
}

static uint32_t clk_readl(QTestState *qts, uint32_t reg)
{
    return qtest_readl(qts, CLOCKS + reg);
}

static void clk_writel(QTestState *qts, uint32_t reg, uint32_t val)
{
    qtest_writel(qts, CLOCKS + reg, val);
}

/*
 * clk_sys at 200 MHz from the locked system PLL, as RP1's boot code leaves
 * them, and what Linux does to a PLL and to clocks
 */
static void test_clocks(void)
{
    QTestState *qts = qtest_init(MACHINE);

    g_assert_cmphex(clk_readl(qts, PLL_SYS + PLL_CS), ==, BIT(31) | 1);
    g_assert_cmphex(clk_readl(qts, PLL_SYS + PLL_FBDIV_INT), ==, 20);
    g_assert_cmphex(clk_readl(qts, PLL_SYS + PLL_PRIM), ==, 0x51010);
    g_assert_cmphex(clk_readl(qts, PLL_SYS + PLL_SEC), ==, BIT(31) | 0x800);
    g_assert_cmphex(clk_readl(qts, CLK_SYS), ==, 0x802);
    g_assert_cmphex(clk_readl(qts, CLK_SYS + 4), ==, 1);
    g_assert_cmphex(clk_readl(qts, CLK_SYS + 12), ==, BIT(2));
    g_assert_cmphex(clk_readl(qts, CLK_UART), ==, 0x840);

    /* A PLL locks once it and its VCO have power */
    g_assert_cmphex(clk_readl(qts, PLL_AUDIO + PLL_CS), ==, 1);
    clk_writel(qts, PLL_AUDIO + PLL_PWR, 0x3f);
    clk_writel(qts, PLL_AUDIO + PLL_FBDIV_INT, 30);
    clk_writel(qts, PLL_AUDIO + PLL_CS, UINT32_MAX);
    g_assert_cmphex(clk_readl(qts, PLL_AUDIO + PLL_CS), ==, 0x13f);
    clk_writel(qts, PLL_AUDIO + PLL_PWR, 0x20);
    g_assert_cmphex(clk_readl(qts, PLL_AUDIO + PLL_CS), ==, 0x13f);
    clk_writel(qts, PLL_AUDIO + PLL_PWR, 0);
    g_assert_cmphex(clk_readl(qts, PLL_AUDIO + PLL_CS), ==, BIT(31) | 0x13f);
    g_assert_cmphex(clk_readl(qts, PLL_AUDIO + PLL_FBDIV_INT), ==, 30);

    /* The second output always says it exists; only one PLL has a third */
    clk_writel(qts, PLL_VIDEO + PLL_SEC, 0x900);
    g_assert_cmphex(clk_readl(qts, PLL_VIDEO + PLL_SEC), ==, BIT(31) | 0x900);
    clk_writel(qts, PLL_AUDIO + PLL_TERN, 0xa00);
    g_assert_cmphex(clk_readl(qts, PLL_AUDIO + PLL_TERN), ==, BIT(31) | 0xa00);
    g_assert_cmphex(clk_readl(qts, PLL_VIDEO + PLL_TERN), ==, 0);

    /* clk_sys's glitch-free mux; the others have only one source */
    clk_writel(qts, CLK_SYS, 0x800);
    g_assert_cmphex(clk_readl(qts, CLK_SYS + 12), ==, BIT(0));
    clk_writel(qts, CLK_PWM0, 0x842);
    clk_writel(qts, CLK_PWM0 + 8, 0x80000000);
    clk_writel(qts, CLK_PWM0 + 12, 0);
    g_assert_cmphex(clk_readl(qts, CLK_PWM0), ==, 0x842);
    g_assert_cmphex(clk_readl(qts, CLK_PWM0 + 8), ==, 0x80000000);
    g_assert_cmphex(clk_readl(qts, CLK_PWM0 + 12), ==, 1);

    /* The atomic aliases, here of the video clocks' block */
    clk_writel(qts, VIDEO_CLK_DPI + ATOMIC_SET, 0x860);
    clk_writel(qts, VIDEO_CLK_DPI + ATOMIC_CLR, 0x20);
    clk_writel(qts, VIDEO_CLK_DPI + ATOMIC_XOR, 0xc0);
    g_assert_cmphex(clk_readl(qts, VIDEO_CLK_DPI), ==, 0x880);

    qtest_system_reset(qts);
    g_assert_cmphex(clk_readl(qts, VIDEO_CLK_DPI), ==, 0);
    g_assert_cmphex(clk_readl(qts, VIDEO_CLK_DPI + 4), ==, 1);
    g_assert_cmphex(clk_readl(qts, PLL_AUDIO + PLL_CS), ==, 1);
    qtest_quit(qts);
}

static void gpio_drive(QTestState *qts, int pin, int level)
{
    qtest_set_irq_in(qts, GPIO_PATH, NULL, pin, level);
}

static void gpio_reset_edges(QTestState *qts, int pin)
{
    qtest_writel(qts, GPIO_CTRL(pin) + ATOMIC_SET, CTRL_IRQRESET);
}

static void test_gpio_reset_values(void)
{
    QTestState *qts = qtest_init(MACHINE);
    static const struct {
        uint32_t base;
        int num;
    } banks[] = { { 0, 28 }, { 0x4000, 6 }, { 0x8000, 20 } };

    for (int b = 0; b < ARRAY_SIZE(banks); b++) {
        for (int i = 0; i < banks[b].num; i++) {
            uint32_t pull = b == 0 && i <= 8 ? PAD_PULL_UP : PAD_PULL_DOWN;

            /* No input buffer, so the pin reads low */
            g_assert_cmphex(qtest_readl(qts, GPIO_STATUS(i) + banks[b].base),
                            ==, LEVEL_LOW | BIT(26));
            g_assert_cmphex(qtest_readl(qts, GPIO_CTRL(i) + banks[b].base),
                            ==, CTRL_RESET);
            g_assert_cmphex(qtest_readl(qts, PAD(i) + banks[b].base), ==,
                            0x92 | pull);
        }
        for (int reg = 0x100; reg <= 0x124; reg += 4) {
            g_assert_cmphex(qtest_readl(qts, IO_BANK + banks[b].base + reg),
                            ==, 0);
        }
        /* Only the bank's own bits stay */
        qtest_writel(qts, RIO_OUT + banks[b].base, UINT32_MAX);
        g_assert_cmphex(qtest_readl(qts, RIO_OUT + banks[b].base), ==,
                        MAKE_64BIT_MASK(0, banks[b].num));
    }
    qtest_quit(qts);
}

/* A pin SYS_RIO drives, and the pad and override fields in its way */
static void test_gpio_output(void)
{
    QTestState *qts = qtest_init(MACHINE);
    const int pin = 17;
    const uint32_t bit = BIT(pin);

    qtest_irq_intercept_out(qts, GPIO_PATH);
    qtest_writel(qts, RIO_OUT + ATOMIC_SET, bit);
    qtest_writel(qts, RIO_OE + ATOMIC_SET, bit);
    qtest_writel(qts, PAD(pin), PAD_IE | PAD_PULL_DOWN);
    /* Not given to SYS_RIO, so at its pull */
    g_assert_false(qtest_get_irq(qts, pin));
    g_assert_cmphex(qtest_readl(qts, RIO_IN) & bit, ==, 0);
    qtest_writel(qts, GPIO_CTRL(pin), FUNC_RIO);
    g_assert_true(qtest_get_irq(qts, pin));
    g_assert_cmphex(qtest_readl(qts, RIO_IN) & bit, ==, bit);
    g_assert_cmphex(qtest_readl(qts, GPIO_STATUS(pin)) & 0xf3f00, ==, 0xe3300);

    qtest_writel(qts, RIO_OUT + ATOMIC_XOR, bit);
    g_assert_false(qtest_get_irq(qts, pin));
    /* OUTOVER: inverted, low, high; OEOVER: disabled, so at its pull */
    qtest_writel(qts, GPIO_CTRL(pin), FUNC_RIO | 1 << 12);
    g_assert_true(qtest_get_irq(qts, pin));
    qtest_writel(qts, GPIO_CTRL(pin), FUNC_RIO | 2 << 12);
    g_assert_false(qtest_get_irq(qts, pin));
    qtest_writel(qts, GPIO_CTRL(pin), FUNC_RIO | 3 << 12);
    g_assert_true(qtest_get_irq(qts, pin));
    qtest_writel(qts, GPIO_CTRL(pin), FUNC_RIO | 3 << 12 | 2 << 14);
    g_assert_false(qtest_get_irq(qts, pin));
    /* The pad's output disable wins */
    qtest_writel(qts, GPIO_CTRL(pin), FUNC_RIO | 3 << 12 | 3 << 14);
    g_assert_true(qtest_get_irq(qts, pin));
    qtest_writel(qts, PAD(pin) + ATOMIC_SET, BIT(7));
    g_assert_false(qtest_get_irq(qts, pin));

    /* PERST# lets go of the pin */
    qtest_writel(qts, PAD(pin) + ATOMIC_CLR, BIT(7));
    g_assert_true(qtest_get_irq(qts, pin));
    qtest_writel(qts, PCIE2 + PCIE_CTRL, 0);
    g_assert_false(qtest_get_irq(qts, pin));
    qtest_quit(qts);
}

/* A pin an outside device drives, or a pull */
static void test_gpio_input(void)
{
    QTestState *qts = qtest_init(MACHINE);
    const int pin = 27;
    const uint32_t bit = BIT(pin);

    qtest_writel(qts, GPIO_CTRL(pin), FUNC_RIO);
    qtest_writel(qts, PAD(pin), PAD_IE | PAD_PULL_UP);
    g_assert_cmphex(qtest_readl(qts, RIO_IN), ==, bit);
    gpio_drive(qts, pin, 0);
    g_assert_cmphex(qtest_readl(qts, RIO_IN), ==, 0);
    gpio_drive(qts, pin, -1);
    g_assert_cmphex(qtest_readl(qts, RIO_IN), ==, bit);

    /* With both pulls the pad holds the last level */
    qtest_writel(qts, PAD(pin), PAD_IE | PAD_PULL_UP | PAD_PULL_DOWN);
    g_assert_cmphex(qtest_readl(qts, RIO_IN), ==, bit);
    gpio_drive(qts, pin, 0);
    gpio_drive(qts, pin, -1);
    g_assert_cmphex(qtest_readl(qts, RIO_IN), ==, 0);

    /* The input buffer off, and INOVER */
    gpio_drive(qts, pin, 1);
    g_assert_cmphex(qtest_readl(qts, RIO_IN), ==, bit);
    qtest_writel(qts, GPIO_CTRL(pin), FUNC_RIO | 1 << 16);
    g_assert_cmphex(qtest_readl(qts, RIO_IN), ==, 0);
    qtest_writel(qts, PAD(pin) + ATOMIC_CLR, PAD_IE);
    g_assert_cmphex(qtest_readl(qts, RIO_IN), ==, bit);
    qtest_writel(qts, GPIO_CTRL(pin), FUNC_RIO);
    g_assert_cmphex(qtest_readl(qts, RIO_IN), ==, 0);

    /* The same from the monitor, and what drives a pin outlasts a reset */
    qtest_writel(qts, PAD(pin), PAD_IE);
    qtest_qmp_assert_success(qts, "{ 'execute': 'qom-set', 'arguments': {"
                             " 'path': %s, 'property': 'gpio27',"
                             " 'value': 'low' } }", GPIO_PATH);
    g_assert_cmphex(qtest_readl(qts, RIO_IN), ==, 0);
    qtest_qmp_assert_success(qts, "{ 'execute': 'qom-set', 'arguments': {"
                             " 'path': %s, 'property': 'gpio27',"
                             " 'value': 'high' } }", GPIO_PATH);
    qtest_system_reset(qts);
    qtest_writel(qts, PAD(pin), PAD_IE);
    g_assert_cmphex(qtest_readl(qts, RIO_IN), ==, bit);
    qtest_quit(qts);
}

/* Events, their enables, and the way of an interrupt to the host */
static void test_gpio_irq(void)
{
    QTestState *qts = qtest_init(MACHINE);
    const int pin = 5;
    const uint32_t bit = BIT(pin);

    msix_setup(qts, 0);
    pcie_cfg_writel(qts, MSIX_CFG(0), MSIX_CFG_ENABLE | MSIX_CFG_IACK_EN);
    gpio_drive(qts, pin, 0);
    qtest_writel(qts, PAD(pin), PAD_IE);
    qtest_writel(qts, GPIO_PCIE_INTE + ATOMIC_SET, bit);
    qtest_writel(qts, GPIO_CTRL(pin), FUNC_RIO | EDGE_HIGH);

    /* A rising edge stays until IRQRESET */
    gpio_drive(qts, pin, 1);
    g_assert_true(msix_fired(qts, 0));
    g_assert_cmphex(qtest_readl(qts, GPIO_PCIE_INTS), ==, bit);
    gpio_drive(qts, pin, 0);
    g_assert_cmphex(qtest_readl(qts, GPIO_PCIE_INTS), ==, bit);
    g_assert_cmphex(qtest_readl(qts, GPIO_STATUS(pin)) & 0x3ff00000, ==,
                    0x30000000 | 0x3 << 24 | BIT(26) | EDGE_LOW | EDGE_HIGH |
                    LEVEL_LOW);
    gpio_reset_edges(qts, pin);
    g_assert_cmphex(qtest_readl(qts, GPIO_PCIE_INTS), ==, 0);
    g_assert_cmphex(qtest_readl(qts, GPIO_CTRL(pin)), ==,
                    FUNC_RIO | EDGE_HIGH);
    pcie_cfg_writel(qts, LINUX_SET + MSIX_CFG(0), MSIX_CFG_IACK);
    g_assert_false(msix_fired(qts, 0));

    /* A level interrupts again after each IACK while it lasts */
    qtest_writel(qts, GPIO_CTRL(pin), FUNC_RIO | LEVEL_LOW);
    g_assert_true(msix_fired(qts, 0));
    gpio_reset_edges(qts, pin);
    pcie_cfg_writel(qts, LINUX_SET + MSIX_CFG(0), MSIX_CFG_IACK);
    g_assert_true(msix_fired(qts, 0));
    gpio_drive(qts, pin, 1);
    pcie_cfg_writel(qts, LINUX_SET + MSIX_CFG(0), MSIX_CFG_IACK);
    g_assert_false(msix_fired(qts, 0));

    /* Not enabled for the host; IRQOVER high; forced */
    qtest_writel(qts, GPIO_PCIE_INTE + ATOMIC_CLR, bit);
    qtest_writel(qts, GPIO_CTRL(pin), FUNC_RIO | 3u << 30);
    g_assert_cmphex(qtest_readl(qts, IO_BANK + 0x100), ==, bit);
    g_assert_cmphex(qtest_readl(qts, GPIO_PCIE_INTS), ==, 0);
    g_assert_false(msix_fired(qts, 0));
    qtest_writel(qts, GPIO_PCIE_INTF, BIT(2));
    g_assert_cmphex(qtest_readl(qts, GPIO_PCIE_INTS), ==, BIT(2));
    g_assert_true(msix_fired(qts, 0));

    /* The other banks have interrupts of their own */
    for (int b = 1; b < 3; b++) {
        msix_setup(qts, b);
        pcie_cfg_writel(qts, MSIX_CFG(b), MSIX_CFG_ENABLE);
        qtest_writel(qts, GPIO_PCIE_INTF + 0x4000 * b, 1);
        g_assert_true(msix_fired(qts, b));
    }
    qtest_quit(qts);
}

/*
 * Each UART sends to and receives from its -serial, the third and later,
 * and has the interrupt the device tree gives it
 */
static void test_uarts(void)
{
    static const int irqs[] = { 25, 42, 43, 44, 45, 46 };
    g_autofree char *dir = g_dir_make_tmp("rp1-uart-XXXXXX", NULL);
    g_autoptr(GString) args = g_string_new(MACHINE " -serial null"
                                           " -serial null");
    int listener[6], fd[6];
    QTestState *qts;

    g_assert_nonnull(dir);
    for (int i = 0; i < 6; i++) {
        struct sockaddr_un addr = { .sun_family = AF_UNIX };

        snprintf(addr.sun_path, sizeof(addr.sun_path), "%s/%d", dir, i);
        listener[i] = socket(AF_UNIX, SOCK_STREAM, 0);
        g_assert_cmpint(listener[i], >=, 0);
        g_assert_no_errno(bind(listener[i], (struct sockaddr *)&addr,
                               sizeof(addr)));
        g_assert_no_errno(listen(listener[i], 1));
        g_string_append_printf(args, " -serial unix:%s", addr.sun_path);
    }
    qts = qtest_init(args->str);

    for (int i = 0; i < 6; i++) {
        char c = 0;

        fd[i] = accept(listener[i], NULL, NULL);
        g_assert_cmpint(fd[i], >=, 0);
        msix_setup(qts, irqs[i]);
        pcie_cfg_writel(qts, MSIX_CFG(irqs[i]), MSIX_CFG_ENABLE);
        qtest_writel(qts, UART(i) + UART_LCRH, 0x60);
        qtest_writel(qts, UART(i) + UART_CR, 0x301);
        qtest_writel(qts, UART(i) + UART_IMSC, UART_RXIM);

        qtest_writel(qts, UART(i) + UART_DR, 'a' + i);
        g_assert_cmpint(read(fd[i], &c, 1), ==, 1);
        g_assert_cmpint(c, ==, 'a' + i);

        c = 'A' + i;
        g_assert_cmpint(write(fd[i], &c, 1), ==, 1);
        while (!(qtest_readq(qts, PCIE_CFG + INTSTATL) & BIT_ULL(irqs[i]))) {
            g_usleep(1000);
        }
        g_assert_true(msix_fired(qts, irqs[i]));
        g_assert_cmphex(qtest_readl(qts, UART(i) + UART_DR), ==, 'A' + i);
    }

    qtest_quit(qts);
    for (int i = 0; i < 6; i++) {
        g_autofree char *path = g_strdup_printf("%s/%d", dir, i);

        close(fd[i]);
        close(listener[i]);
        unlink(path);
    }
    rmdir(dir);
}

static void wait_for_migration(QTestState *qts)
{
    for (;;) {
        QDict *rsp = qtest_qmp(qts, "{ 'execute': 'query-migrate' }");
        QDict *ret = qdict_get_qdict(rsp, "return");
        const char *status = qdict_haskey(ret, "status") ?
                             qdict_get_str(ret, "status") : "none";
        bool done = !strcmp(status, "completed");

        g_assert_cmpstr(status, !=, "failed");
        qobject_unref(rsp);
        if (done) {
            return;
        }
        g_usleep(10 * 1000);
    }
}

static void test_i2c_config(void)
{
    QTestState *qts = qtest_init(MACHINE);

    for (int n = 0; n < 7; n++) {
        g_assert_cmphex(qtest_readl(qts, I2C(n) + IC_COMP_TYPE), ==,
                        0x44570140);
        g_assert_cmphex(qtest_readl(qts, I2C(n) + IC_COMP_VERSION), ==,
                        0x3230322a);
        /* 32-entry FIFOs, and fast mode plus at most */
        g_assert_cmphex(qtest_readl(qts, I2C(n) + IC_COMP_PARAM_1), ==,
                        0x001f1faa);

        /* The empty transmit FIFO of an enabled controller interrupts */
        g_assert_cmphex(pcie_cfg_readl(qts, INTSTATL), ==, 0);
        qtest_writel(qts, I2C(n) + IC_INTR_MASK, INTR_TX_EMPTY);
        qtest_writel(qts, I2C(n) + IC_ENABLE, 1);
        g_assert_cmphex(pcie_cfg_readl(qts, INTSTATL), ==, BIT(I2C_IRQ(n)));
        qtest_writel(qts, I2C(n) + IC_ENABLE, 0);
        g_assert_cmphex(pcie_cfg_readl(qts, INTSTATL), ==, 0);
    }
    qtest_quit(qts);
}

/* Transfers with an EEPROM, without disabling the controller between them */
static void test_i2c_transfer(void)
{
    static const uint8_t text[] = "raspi5b!";
    QTestState *qts = qtest_init(MACHINE " -device at24c-eeprom,"
                                 "bus=rp1-i2c1,address=0x50,rom-size=256");
    const uint64_t i2c = I2C(1);

    qtest_writel(qts, i2c + IC_CON, IC_CON_MASTER | IC_CON_RESTART_EN |
                 IC_CON_SLAVE_DISABLE | 1 << 1);
    qtest_writel(qts, i2c + IC_TAR, EEPROM_ADDR);
    qtest_writel(qts, i2c + IC_RX_TL, 7);
    qtest_writel(qts, i2c + IC_INTR_MASK, INTR_RX_FULL);
    qtest_writel(qts, i2c + IC_ENABLE, 1);
    g_assert_cmphex(qtest_readl(qts, i2c + IC_STATUS), ==, STATUS_IDLE);

    /* Write the text at 0x10 */
    qtest_writel(qts, i2c + IC_DATA_CMD, 0x10);
    g_assert_cmphex(qtest_readl(qts, i2c + IC_STATUS), ==,
                    STATUS_IDLE | STATUS_ACTIVE);
    for (int i = 0; i < 8; i++) {
        qtest_writel(qts, i2c + IC_DATA_CMD,
                     text[i] | (i == 7 ? CMD_STOP : 0));
    }
    g_assert_cmphex(qtest_readl(qts, i2c + IC_STATUS), ==, STATUS_IDLE);
    g_assert_true(qtest_readl(qts, i2c + IC_RAW_INTR_STAT) & INTR_STOP_DET);
    qtest_readl(qts, i2c + IC_CLR_STOP_DET);
    g_assert_false(qtest_readl(qts, i2c + IC_RAW_INTR_STAT) & INTR_STOP_DET);

    /* Two writes with a RESTART between them: the second's address is new */
    qtest_writel(qts, i2c + IC_DATA_CMD, 0x40);
    qtest_writel(qts, i2c + IC_DATA_CMD, CMD_RESTART | 0x10);

    /* Read the text back, after the RESTART that the direction asks for */
    for (int i = 0; i < 8; i++) {
        g_assert_cmphex(pcie_cfg_readl(qts, INTSTATL), ==, 0);
        qtest_writel(qts, i2c + IC_DATA_CMD,
                     CMD_READ | (i == 7 ? CMD_STOP : 0));
    }
    g_assert_cmphex(pcie_cfg_readl(qts, INTSTATL), ==, BIT(I2C_IRQ(1)));
    g_assert_cmpuint(qtest_readl(qts, i2c + IC_RXFLR), ==, 8);
    g_assert_cmphex(qtest_readl(qts, i2c + IC_STATUS), ==,
                    STATUS_IDLE | STATUS_RFNE);
    for (int i = 0; i < 8; i++) {
        g_assert_cmphex(qtest_readl(qts, i2c + IC_DATA_CMD), ==, text[i]);
        g_assert_cmphex(pcie_cfg_readl(qts, INTSTATL), ==, 0);
    }
    g_assert_cmphex(qtest_readl(qts, i2c + IC_STATUS), ==, STATUS_IDLE);

    /* The receive FIFO holds 32 bytes */
    for (int i = 0; i < 32; i++) {
        g_assert_false(qtest_readl(qts, i2c + IC_STATUS) & STATUS_RFF);
        qtest_writel(qts, i2c + IC_DATA_CMD, CMD_READ);
    }
    g_assert_true(qtest_readl(qts, i2c + IC_STATUS) & STATUS_RFF);

    /* Disabling the controller ends the transfer and empties the FIFO */
    qtest_writel(qts, i2c + IC_ENABLE, 0);
    g_assert_cmphex(qtest_readl(qts, i2c + IC_STATUS), ==, STATUS_IDLE);
    g_assert_cmpuint(qtest_readl(qts, i2c + IC_RXFLR), ==, 0);
    g_assert_cmphex(pcie_cfg_readl(qts, INTSTATL), ==, 0);
    qtest_quit(qts);
}

/* An address nobody answers aborts the transfer, until that is acknowledged */
static void test_i2c_nack(void)
{
    QTestState *qts = qtest_init(MACHINE " -device at24c-eeprom,"
                                 "bus=rp1-i2c0,address=0x50,rom-size=256");
    const uint64_t i2c = I2C(0);

    qtest_writel(qts, i2c + IC_TAR, EEPROM_ADDR + 1);
    qtest_writel(qts, i2c + IC_INTR_MASK, INTR_TX_ABRT);
    qtest_writel(qts, i2c + IC_ENABLE, 1);
    qtest_writel(qts, i2c + IC_DATA_CMD, 0);
    g_assert_cmphex(pcie_cfg_readl(qts, INTSTATL), ==, BIT(I2C_IRQ(0)));
    g_assert_cmphex(qtest_readl(qts, i2c + IC_TX_ABRT_SOURCE), ==, BIT(0));
    g_assert_true(qtest_readl(qts, i2c + IC_RAW_INTR_STAT) & INTR_STOP_DET);
    g_assert_cmphex(qtest_readl(qts, i2c + IC_STATUS), ==, STATUS_IDLE);

    /* Commands are discarded meanwhile, for a device that would answer too */
    qtest_writel(qts, i2c + IC_TAR, EEPROM_ADDR);
    qtest_writel(qts, i2c + IC_DATA_CMD, CMD_READ | CMD_STOP);
    g_assert_cmpuint(qtest_readl(qts, i2c + IC_RXFLR), ==, 0);

    qtest_readl(qts, i2c + IC_CLR_TX_ABRT);
    g_assert_cmphex(qtest_readl(qts, i2c + IC_TX_ABRT_SOURCE), ==, 0);
    g_assert_cmphex(pcie_cfg_readl(qts, INTSTATL), ==, 0);
    qtest_writel(qts, i2c + IC_DATA_CMD, CMD_READ | CMD_STOP);
    g_assert_cmpuint(qtest_readl(qts, i2c + IC_RXFLR), ==, 1);
    qtest_quit(qts);
}

/* An EEPROM whose address is cut short is read from within its memory */
static void test_i2c_short_address(void)
{
    QTestState *qts = qtest_init(MACHINE " -device at24c-eeprom,"
                                 "bus=rp1-i2c1,address=0x50,rom-size=4096");
    const uint64_t i2c = I2C(1);

    qtest_writel(qts, i2c + IC_TAR, EEPROM_ADDR);
    qtest_writel(qts, i2c + IC_ENABLE, 1);
    qtest_writel(qts, i2c + IC_DATA_CMD, 0x0f);
    qtest_writel(qts, i2c + IC_DATA_CMD, 0xff);
    qtest_writel(qts, i2c + IC_DATA_CMD, CMD_STOP | 0x5a);

    /* The model keeps the bits that it got: 0xffff, modulo the size */
    qtest_writel(qts, i2c + IC_DATA_CMD, CMD_STOP | 0xff);
    qtest_writel(qts, i2c + IC_DATA_CMD, CMD_STOP | 0xff);
    qtest_writel(qts, i2c + IC_DATA_CMD, CMD_READ | CMD_STOP);
    g_assert_cmphex(qtest_readl(qts, i2c + IC_DATA_CMD), ==, 0x5a);
    qtest_quit(qts);
}

/* Set up the controller at @spi, disabled, for 8-bit frames to device 0 */
static void adc_set(QTestState *qts, const char *name, int value)
{
    qtest_qmp_assert_success(qts, "{ 'execute': 'qom-set', 'arguments': "
                             "{ 'path': %s, 'property': %s, 'value': %d } }",
                             ADC_PATH, name, value);
}

static uint32_t adc_convert(QTestState *qts, int channel)
{
    qtest_writel(qts, ADC_CS, ADC_CS_EN | ADC_CS_TS_EN | ADC_CS_START_ONCE |
                 ADC_CS_AINSEL(channel));
    g_assert_cmphex(qtest_readl(qts, ADC_CS), ==, ADC_CS_READY | ADC_CS_EN |
                    ADC_CS_TS_EN | ADC_CS_AINSEL(channel));
    return qtest_readl(qts, ADC_RESULT);
}

static void test_adc_single(void)
{
    QTestState *qts = qtest_init(MACHINE);

    /* The converter is off after a reset, and does nothing */
    g_assert_cmphex(qtest_readl(qts, ADC_CS), ==, 0);
    adc_set(qts, "input0", 3300);
    qtest_writel(qts, ADC_CS, ADC_CS_START_ONCE);
    g_assert_cmphex(qtest_readl(qts, ADC_RESULT), ==, 0);

    /* The inputs, in millivolts, of 3300 */
    adc_set(qts, "input1", 1650);
    adc_set(qts, "input3", 1);
    g_assert_cmpuint(adc_convert(qts, 0), ==, 4095);
    g_assert_cmpuint(adc_convert(qts, 1), ==, 2048);
    g_assert_cmpuint(adc_convert(qts, 2), ==, 0);
    g_assert_cmpuint(adc_convert(qts, 3), ==, 1);
    g_assert_cmpuint(adc_convert(qts, 5), ==, 0);

    /* 0.706 V at 27 degrees C, and 172.1 mV less for 100 degrees more */
    adc_set(qts, "temperature", 27000);
    g_assert_cmpuint(adc_convert(qts, 4), ==, 876);
    adc_set(qts, "temperature", 127000);
    g_assert_cmpuint(adc_convert(qts, 4), ==, 663);
    qtest_writel(qts, ADC_CS + ATOMIC_CLR, ADC_CS_TS_EN);
    qtest_writel(qts, ADC_CS + ATOMIC_SET, ADC_CS_START_ONCE);
    g_assert_cmpuint(qtest_readl(qts, ADC_RESULT), ==, 0);

    /* The registers keep what they define */
    qtest_writel(qts, ADC_DIV, UINT32_MAX);
    g_assert_cmphex(qtest_readl(qts, ADC_DIV), ==, 0xffffff);
    qtest_writel(qts, ADC_CS, UINT32_MAX & ~ADC_CS_EN);
    g_assert_cmphex(qtest_readl(qts, ADC_CS), ==, 0x1f700a);
    qtest_quit(qts);
}

/* Free-running conversions, 2 us each, of inputs 1 and 3 in turn */
static void test_adc_fifo(void)
{
    QTestState *qts = qtest_init(MACHINE);

    adc_set(qts, "input1", 1650);
    adc_set(qts, "input3", 3300);
    qtest_writel(qts, ADC_FCS, ADC_FCS_EN | ADC_FCS_THRESH(4));
    qtest_writel(qts, ADC_INTE, 1);
    qtest_writel(qts, ADC_CS, ADC_CS_EN | ADC_CS_START_MANY |
                 ADC_CS_AINSEL(1) | ADC_CS_RROBIN(BIT(1) | BIT(3)));
    qtest_clock_step(qts, 4 * 1920 - 1);
    g_assert_cmphex(qtest_readl(qts, ADC_FCS), ==, ADC_FCS_EN |
                    ADC_FCS_LEVEL(3) | ADC_FCS_THRESH(4));
    g_assert_cmphex(qtest_readq(qts, PCIE_CFG + INTSTATL), ==, 0);

    /* The fourth reaches the threshold without anyone looking */
    qtest_clock_step(qts, 2);
    g_assert_cmphex(qtest_readq(qts, PCIE_CFG + INTSTATL), ==,
                    BIT_ULL(ADC_IRQ));
    g_assert_cmphex(qtest_readl(qts, ADC_INTS), ==, 1);

    /* A read of the XOR alias leaves the sample there */
    g_assert_cmpuint(qtest_readl(qts, ADC_FIFO + ATOMIC_XOR), ==, 2048);
    g_assert_cmpuint(qtest_readl(qts, ADC_FIFO), ==, 2048);
    g_assert_cmpuint(qtest_readl(qts, ADC_FIFO), ==, 4095);
    g_assert_cmphex(qtest_readq(qts, PCIE_CFG + INTSTATL), ==, 0);

    /* A second later: full, and the samples since then lost */
    qtest_clock_step(qts, 1000000000);
    g_assert_cmphex(qtest_readl(qts, ADC_FCS), ==, ADC_FCS_EN | ADC_FCS_FULL |
                    ADC_FCS_OVER | ADC_FCS_LEVEL(8) | ADC_FCS_THRESH(4));
    qtest_writel(qts, ADC_CS, 0);
    for (int i = 0; i < 8; i++) {
        g_assert_cmpuint(qtest_readl(qts, ADC_FIFO), ==, i % 2 ? 4095 : 2048);
    }
    g_assert_cmpuint(qtest_readl(qts, ADC_FIFO), ==, 0);
    g_assert_cmphex(qtest_readl(qts, ADC_FCS), ==, ADC_FCS_EN | ADC_FCS_EMPTY |
                    ADC_FCS_UNDER | ADC_FCS_OVER | ADC_FCS_THRESH(4));
    qtest_writel(qts, ADC_FCS, ADC_FCS_UNDER | ADC_FCS_EN | ADC_FCS_SHIFT);
    g_assert_cmphex(qtest_readl(qts, ADC_FCS), ==, ADC_FCS_EN | ADC_FCS_SHIFT |
                    ADC_FCS_EMPTY | ADC_FCS_OVER);

    /* Paced by DIV, 1000 cycles of 20 ns each; in 8 bits */
    qtest_writel(qts, ADC_DIV, 999 << 8);
    qtest_writel(qts, ADC_CS, ADC_CS_EN | ADC_CS_START_MANY |
                 ADC_CS_AINSEL(1));
    qtest_clock_step(qts, 45000);
    g_assert_cmphex(qtest_readl(qts, ADC_FCS) & ADC_FCS_LEVEL(0xf), ==,
                    ADC_FCS_LEVEL(2));
    g_assert_cmphex(qtest_readl(qts, ADC_FIFO), ==, 0x80);

    qtest_writel(qts, ADC_CS, 0);
    qtest_writel(qts, ADC_INTE, 0);
    g_assert_cmphex(qtest_readl(qts, ADC_INTR), ==, 1);
    g_assert_cmphex(qtest_readl(qts, ADC_INTS), ==, 0);
    qtest_writel(qts, ADC_INTF, 1);
    g_assert_cmphex(qtest_readq(qts, PCIE_CFG + INTSTATL), ==,
                    BIT_ULL(ADC_IRQ));
    qtest_quit(qts);
}

static void assert_duty(QTestState *qts, int pwm, int channel, int ppm)
{
    g_autofree char *path = g_strdup_printf("/machine/rp1/pwm[%d]", pwm);
    g_autofree char *name = g_strdup_printf("duty%d", channel);
    QDict *rsp = qtest_qmp(qts, "{ 'execute': 'qom-get', 'arguments': "
                           "{ 'path': %s, 'property': %s } }", path, name);

    g_assert_cmpint(qdict_get_int(rsp, "return"), ==, ppm);
    qobject_unref(rsp);
}

static void test_pwm(void)
{
    QTestState *qts = qtest_init(MACHINE);
    static const int irq[] = { 5, 41 };

    for (int i = 0; i < ARRAY_SIZE(irq); i++) {
        uint64_t pwm = PWM(i);

        g_assert_cmphex(qtest_readl(qts, pwm + PWM_FIFO_CTRL), ==, 0x20000);
        g_assert_cmphex(qtest_readl(qts, pwm + PWM_CHAN_CTRL(3)), ==, 0x100);

        /* As Linux sets a quarter of 41566 ns up on channel 3 */
        qtest_writel(qts, pwm + PWM_CHAN_CTRL(3), 0x101);
        qtest_writel(qts, pwm + PWM_CHAN_DUTY(3), 520);
        qtest_writel(qts, pwm + PWM_CHAN_RANGE(3), 2080);
        qtest_writel(qts, pwm + PWM_GLOBAL_CTRL, BIT(3));
        assert_duty(qts, i, 3, 0);
        qtest_writel(qts, pwm + PWM_GLOBAL_CTRL, PWM_SET_UPDATE | BIT(3));
        assert_duty(qts, i, 3, 250000);
        g_assert_cmphex(qtest_readl(qts, pwm + PWM_GLOBAL_CTRL), ==, BIT(3));

        /* The duty cycle changes at once, INVERT with the next update */
        qtest_writel(qts, pwm + PWM_CHAN_DUTY(3), 1040);
        assert_duty(qts, i, 3, 500000);
        qtest_writel(qts, pwm + PWM_CHAN_DUTY(3), 520);
        qtest_writel(qts, pwm + PWM_CHAN_CTRL(3) + ATOMIC_SET, BIT(3));
        assert_duty(qts, i, 3, 250000);
        qtest_writel(qts, pwm + PWM_GLOBAL_CTRL + ATOMIC_SET, PWM_SET_UPDATE);
        assert_duty(qts, i, 3, 750000);

        /* A channel bound to the common range and duty cycle */
        qtest_writel(qts, pwm + PWM_COMMON_RANGE, 100);
        qtest_writel(qts, pwm + PWM_COMMON_DUTY, 200);
        qtest_writel(qts, pwm + PWM_CHAN_CTRL(0), 0x112);
        qtest_writel(qts, pwm + PWM_GLOBAL_CTRL, PWM_SET_UPDATE | BIT(0));
        assert_duty(qts, i, 0, 1000000);
        assert_duty(qts, i, 3, 0);

        /* The fan's speed goes here */
        qtest_writel(qts, pwm + PWM_CHAN_PHASE(2), 1234);
        g_assert_cmpuint(qtest_readl(qts, pwm + PWM_CHAN_PHASE(2)), ==, 1234);

        g_assert_cmphex(qtest_readl(qts, pwm + PWM_INTR), ==, 0x14);
        g_assert_cmphex(qtest_readq(qts, PCIE_CFG + INTSTATL), ==, 0);
        qtest_writel(qts, pwm + PWM_INTE, BIT(2));
        g_assert_cmphex(qtest_readl(qts, pwm + PWM_INTS), ==, BIT(2));
        g_assert_cmphex(qtest_readq(qts, PCIE_CFG + INTSTATL), ==,
                        BIT_ULL(irq[i]));
        qtest_writel(qts, pwm + PWM_INTE, 0);
        qtest_writel(qts, pwm + PWM_INTF, BIT(8));
        g_assert_cmphex(qtest_readq(qts, PCIE_CFG + INTSTATL), ==,
                        BIT_ULL(irq[i]));
        qtest_writel(qts, pwm + PWM_INTF, 0);
    }
    qtest_quit(qts);
}

static void test_sdio(void)
{
    QTestState *qts = qtest_initf("%s -drive if=none,id=card,driver=null-co,"
                                  "size=4M -device sd-card,bus=rp1-sdio1,"
                                  "drive=card", MACHINE);

    for (int i = 0; i < 2; i++) {
        uint64_t sd = SDIO(i), cfg = SDIO_CFG(i);

        g_assert_cmphex(qtest_readq(qts, sd + SDHC_CAPAREG), ==,
                        0x7156832b2ULL);
        /* Each controller has a slot of its own */
        g_assert_cmpint(!!(qtest_readl(qts, sd + SDHC_PRNSTS) & BIT(16)), ==,
                        i);

        /* CMD0 completes, and interrupts */
        qtest_writew(qts, sd + SDHC_NORINTSTSEN, 1);
        qtest_writew(qts, sd + SDHC_NORINTSIGEN, 1);
        qtest_writew(qts, sd + SDHC_CLKCON, 0x7);
        g_assert_cmphex(qtest_readq(qts, PCIE_CFG + INTSTATL), ==, 0);
        qtest_writew(qts, sd + SDHC_CMDREG, 0);
        g_assert_cmphex(qtest_readq(qts, PCIE_CFG + INTSTATL), ==,
                        BIT_ULL(SDIO_IRQ(i)));
        qtest_writew(qts, sd + SDHC_NORINTSTS, 1);
        g_assert_cmphex(qtest_readq(qts, PCIE_CFG + INTSTATL), ==, 0);

        /* The clock generator, as Linux sets it up for 400 kHz */
        g_assert_cmphex(qtest_readl(qts, cfg + SDIO_CFG_CS), ==, 1);
        g_assert_cmphex(qtest_readl(qts, cfg + SDIO_CFG_NDIV), ==, 0x110000);
        qtest_writel(qts, cfg + SDIO_CFG_MODE, 0x20000);
        qtest_writel(qts, cfg + SDIO_CFG_RX_DELAY, 0x1206);
        g_assert_cmphex(qtest_readl(qts, cfg + SDIO_CFG_RX_DELAY), ==,
                        0x601206);
        qtest_writel(qts, cfg + SDIO_CFG_USE_LOCAL, 0x51001);
        qtest_writel(qts, cfg + SDIO_CFG_CS, 0);
        g_assert_cmphex(qtest_readl(qts, cfg + SDIO_CFG_CS), ==, 0x10100);
        qtest_writel(qts, cfg + SDIO_CFG_LOCAL, 0x51000 | 124);
        g_assert_cmphex(qtest_readl(qts, cfg + SDIO_CFG_CS), ==, 0x11100);
        g_assert_cmphex(qtest_readl(qts, cfg + SDIO_CFG_NDIV), ==,
                        125 << 20 | 1 << 16);
        qtest_writel(qts, cfg + SDIO_CFG_LOCAL + ATOMIC_SET, 0x3ff);
        g_assert_cmphex(qtest_readl(qts, cfg + SDIO_CFG_NDIV), ==,
                        256 << 20 | 4 << 16);
    }
    qtest_quit(qts);
}

static void spi_setup(QTestState *qts, uint64_t spi, uint32_t ctrlr0)
{
    qtest_writel(qts, spi + SSI_SSIENR, 0);
    qtest_writel(qts, spi + SSI_CTRLR0, CTRLR0_DFS(8) | ctrlr0);
    qtest_writel(qts, spi + SSI_BAUDR, 20);
    qtest_writel(qts, spi + SSI_SER, 1);
    qtest_writel(qts, spi + SSI_IMR, 0);
}

static void spi_wait(QTestState *qts, uint64_t spi)
{
    while (qtest_readl(qts, spi + SSI_SR) & SR_BUSY) {
        ;
    }
}

static void assert_pin(QTestState *qts, int pin, const char *level)
{
    g_autofree char *name = g_strdup_printf("gpio%d", pin);
    QDict *rsp = qtest_qmp(qts, "{ 'execute': 'qom-get', 'arguments': "
                           "{ 'path': %s, 'property': %s } }", GPIO_PATH, name);

    g_assert_cmpstr(qdict_get_str(rsp, "return"), ==, level);
    qobject_unref(rsp);
}

static void test_spi_config(void)
{
    static const struct {
        uint64_t base;
        uint32_t cs;
        int irq;
    } spi[] = {
        { SPI0, 0xf, SPI0_IRQ },
        { SPI1, 0x7, 20 },
        { RP1_PERIPH + 0x58000, 0x3, 21 },
        { RP1_PERIPH + 0x5c000, 0x3, 22 },
        { RP1_PERIPH + 0x64000, 0x3, 24 },
        { SPI6, 0x7, 54 },
        { SPI8, 0x3, 56 },
    };
    QTestState *qts = qtest_init(MACHINE);

    for (int i = 0; i < ARRAY_SIZE(spi); i++) {
        uint64_t base = spi[i].base;
        uint32_t depth;

        g_assert_cmphex(qtest_readl(qts, base + SSI_VERSION_ID), ==,
                        0x3430322a);
        /* As Linux finds the chip selects, the FIFOs' depth and DFS_32 */
        qtest_writel(qts, base + SSI_SER, 0xffff);
        g_assert_cmphex(qtest_readl(qts, base + SSI_SER), ==, spi[i].cs);
        for (depth = 1; depth < 256; depth++) {
            qtest_writel(qts, base + SSI_TXFTLR, depth);
            if (qtest_readl(qts, base + SSI_TXFTLR) != depth) {
                break;
            }
        }
        g_assert_cmpuint(depth, ==, 64);
        qtest_writel(qts, base + SSI_CTRLR0, UINT32_MAX);
        g_assert_cmphex(qtest_readl(qts, base + SSI_CTRLR0) & 0xf, ==, 0);

        /* An enabled controller with an empty FIFO interrupts */
        g_assert_cmphex(qtest_readq(qts, PCIE_CFG + INTSTATL), ==, 0);
        qtest_writel(qts, base + SSI_SSIENR, 1);
        g_assert_cmphex(qtest_readq(qts, PCIE_CFG + INTSTATL), ==,
                        BIT_ULL(spi[i].irq));
        qtest_writel(qts, base + SSI_CTRLR0, 0);
        g_assert_cmphex(qtest_readl(qts, base + SSI_CTRLR0), !=, 0);
        qtest_writel(qts, base + SSI_SSIENR, 0);
    }
    qtest_quit(qts);
}

/* The shift register's loop: the FIFOs, their interrupts and frame sizes */
static void test_spi_fifo(void)
{
    QTestState *qts = qtest_init(MACHINE);

    spi_setup(qts, SPI1, CTRLR0_SRL);
    qtest_writel(qts, SPI1 + SSI_SER, 0);
    qtest_writel(qts, SPI1 + SSI_TXFTLR, 1);
    qtest_writel(qts, SPI1 + SSI_RXFTLR, 2);
    qtest_writel(qts, SPI1 + SSI_SSIENR, 1);
    g_assert_cmphex(qtest_readl(qts, SPI1 + SSI_RISR), ==, RISR_TXE);

    /* Frames wait for a chip select */
    for (int i = 0; i < 3; i++) {
        qtest_writel(qts, SPI1 + SSI_DR, 0xabcd00 + i);
    }
    g_assert_cmphex(qtest_readl(qts, SPI1 + SSI_SR), ==, SR_TFNF);
    g_assert_cmpuint(qtest_readl(qts, SPI1 + SSI_TXFLR), ==, 3);
    g_assert_cmphex(qtest_readl(qts, SPI1 + SSI_RISR), ==, 0);
    qtest_writel(qts, SPI1 + SSI_SER, 1);
    g_assert_cmpuint(qtest_readl(qts, SPI1 + SSI_TXFLR), ==, 0);
    g_assert_cmpuint(qtest_readl(qts, SPI1 + SSI_RXFLR), ==, 3);
    g_assert_cmphex(qtest_readl(qts, SPI1 + SSI_RISR), ==,
                    RISR_TXE | RISR_RXF);
    for (int i = 0; i < 3; i++) {
        g_assert_cmphex(qtest_readl(qts, SPI1 + SSI_DR), ==, i);
    }
    g_assert_cmphex(qtest_readl(qts, SPI1 + SSI_RISR), ==, RISR_TXE);
    g_assert_cmphex(qtest_readl(qts, SPI1 + SSI_DR), ==, 0);
    g_assert_cmphex(qtest_readl(qts, SPI1 + SSI_RISR), ==,
                    RISR_TXE | RISR_RXU);
    g_assert_cmphex(qtest_readl(qts, SPI1 + SSI_ICR), ==, 1);
    g_assert_cmphex(qtest_readl(qts, SPI1 + SSI_RISR), ==, RISR_TXE);

    /*
     * Software that fills both FIFOs and then reads loses nothing but what
     * it writes to the full one
     */
    for (int i = 0; i < 129; i++) {
        qtest_writel(qts, SPI1 + SSI_DR, i);
    }
    g_assert_cmphex(qtest_readl(qts, SPI1 + SSI_SR), ==,
                    SR_BUSY | SR_RFNE | SR_RFF);
    g_assert_cmphex(qtest_readl(qts, SPI1 + SSI_RISR), ==,
                    RISR_RXF | RISR_TXO);
    qtest_readl(qts, SPI1 + SSI_ICR);
    for (int i = 0; i < 128; i++) {
        g_assert_cmphex(qtest_readl(qts, SPI1 + SSI_DR), ==, i);
    }

    /* Software that ignores what it receives loses that */
    for (int i = 0; i < 100; i++) {
        qtest_writel(qts, SPI1 + SSI_DR, i);
    }
    spi_wait(qts, SPI1);
    g_assert_cmphex(qtest_readl(qts, SPI1 + SSI_SR), ==,
                    SR_TFNF | SR_TFE | SR_RFNE | SR_RFF);
    g_assert_cmphex(qtest_readl(qts, SPI1 + SSI_RISR), ==,
                    RISR_TXE | RISR_RXF | RISR_RXO);

    /* Disabling empties the FIFOs */
    qtest_writel(qts, SPI1 + SSI_SSIENR, 0);
    g_assert_cmphex(qtest_readl(qts, SPI1 + SSI_SR), ==, SR_TFNF | SR_TFE);

    qtest_writel(qts, SPI1 + SSI_CTRLR0, CTRLR0_DFS(32) | CTRLR0_SRL);
    qtest_writel(qts, SPI1 + SSI_SSIENR, 1);
    qtest_writel(qts, SPI1 + SSI_DR, 0x12345678);
    g_assert_cmphex(qtest_readl(qts, SPI1 + SSI_DR), ==, 0x12345678);
    qtest_quit(qts);
}

/* A flash, with SPI0's own chip select on GPIO 8 */
static void test_spi_flash(void)
{
    QTestState *qts = qtest_init(MACHINE FLASH);

    qtest_writel(qts, GPIO_CTRL(SPI_CE0), 0);
    qtest_writel(qts, PAD(SPI_CE0), PAD_PULL_UP);
    spi_setup(qts, SPI0, 0);
    qtest_writel(qts, SPI0 + SSI_SSIENR, 1);
    assert_pin(qts, SPI_CE0, "high");

    /* The identifier, by sending and receiving */
    for (int i = 0; i < 4; i++) {
        qtest_writel(qts, SPI0 + SSI_DR, i ? 0 : FLASH_READ_ID);
        /* The chip select stays asserted for software that polls SR */
        g_assert_true(qtest_readl(qts, SPI0 + SSI_SR) & SR_TFNF);
        assert_pin(qts, SPI_CE0, "low");
    }
    qtest_readl(qts, SPI0 + SSI_DR);
    for (int i = 0; i < 3; i++) {
        g_assert_cmphex(qtest_readl(qts, SPI0 + SSI_DR), ==,
                        extract32(FLASH_ID, 16 - 8 * i, 8));
    }
    spi_wait(qts, SPI0);
    assert_pin(qts, SPI_CE0, "high");

    /* Program 256 bytes, by sending only: a transfer for each command */
    spi_setup(qts, SPI0, CTRLR0_TMOD(TX_ONLY));
    qtest_writel(qts, SPI0 + SSI_SSIENR, 1);
    qtest_writel(qts, SPI0 + SSI_DR, FLASH_WRITE_ENABLE);
    spi_wait(qts, SPI0);
    qtest_writel(qts, SPI0 + SSI_DR, FLASH_PROGRAM);
    for (int i = 0; i < 3; i++) {
        qtest_writel(qts, SPI0 + SSI_DR, 0);
    }
    for (int i = 0; i < 256; i++) {
        qtest_writel(qts, SPI0 + SSI_DR, i);
    }
    spi_wait(qts, SPI0);

    /* Read them, by an EEPROM read of 256 frames, more than the FIFO holds */
    spi_setup(qts, SPI0, CTRLR0_TMOD(EEPROM_READ));
    qtest_writel(qts, SPI0 + SSI_CTRLR1, 255);
    qtest_writel(qts, SPI0 + SSI_SSIENR, 1);
    qtest_writel(qts, SPI0 + SSI_DR, FLASH_READ);
    for (int i = 0; i < 3; i++) {
        qtest_writel(qts, SPI0 + SSI_DR, 0);
    }
    for (int i = 0; i < 256; i++) {
        g_assert_true(qtest_readl(qts, SPI0 + SSI_RXFLR) > 0);
        g_assert_cmphex(qtest_readl(qts, SPI0 + SSI_DR), ==, i);
    }
    g_assert_cmpuint(qtest_readl(qts, SPI0 + SSI_RXFLR), ==, 0);
    g_assert_cmphex(qtest_readl(qts, SPI0 + SSI_RISR), ==, RISR_TXE);
    qtest_quit(qts);
}

/* The flash as Linux uses it: the chip select is a GPIO */
static void test_spi_gpio_cs(void)
{
    QTestState *qts = qtest_init(MACHINE FLASH);

    qtest_writel(qts, GPIO_CTRL(SPI_CE0), FUNC_RIO);
    qtest_writel(qts, PAD(SPI_CE0), PAD_PULL_UP);
    qtest_writel(qts, RIO_OUT, BIT(SPI_CE0));
    qtest_writel(qts, RIO_OE, BIT(SPI_CE0));

    spi_setup(qts, SPI0, 0);
    qtest_writel(qts, SPI0 + SSI_SSIENR, 1);

    /* Two rounds, as a chip select that stays low would spoil the second */
    for (int round = 0; round < 2; round++) {
        qtest_writel(qts, SPI0 + SSI_SSIENR, 0);
        qtest_writel(qts, SPI0 + SSI_CTRLR0, CTRLR0_DFS(8));
        qtest_writel(qts, SPI0 + SSI_SSIENR, 1);
        qtest_writel(qts, RIO_OUT, 0);
        qtest_writel(qts, SPI0 + SSI_DR, FLASH_READ_ID);
        g_assert_cmphex(qtest_readl(qts, SPI0 + SSI_DR), ==, 0);

        /* Receive the identifier as one 24-bit frame, without sending */
        qtest_writel(qts, SPI0 + SSI_SSIENR, 0);
        qtest_writel(qts, SPI0 + SSI_CTRLR0,
                     CTRLR0_DFS(24) | CTRLR0_TMOD(RX_ONLY));
        qtest_writel(qts, SPI0 + SSI_CTRLR1, 0);
        qtest_writel(qts, SPI0 + SSI_SSIENR, 1);
        qtest_writel(qts, SPI0 + SSI_DR, 0);
        g_assert_cmpuint(qtest_readl(qts, SPI0 + SSI_RXFLR), ==, 1);
        g_assert_cmphex(qtest_readl(qts, SPI0 + SSI_DR), ==, FLASH_ID);
        qtest_writel(qts, RIO_OUT, BIT(SPI_CE0));
    }

    /* Deselected, the flash does not answer */
    qtest_writel(qts, SPI0 + SSI_DR, 0);
    g_assert_cmphex(qtest_readl(qts, SPI0 + SSI_DR), ==, 0);
    qtest_quit(qts);
}

static uint32_t gem_readl(QTestState *qts, uint32_t reg)
{
    return qtest_readl(qts, GEM + reg);
}

static void gem_writel(QTestState *qts, uint32_t reg, uint32_t val)
{
    qtest_writel(qts, GEM + reg, val);
}

static uint16_t phy_read(QTestState *qts, int addr, int reg)
{
    gem_writel(qts, GEM_PHYMNTNC, 0x60020000 | addr << 23 | reg << 18);
    return gem_readl(qts, GEM_PHYMNTNC);
}

static void phy_write(QTestState *qts, int addr, int reg, uint16_t val)
{
    gem_writel(qts, GEM_PHYMNTNC, 0x50020000 | addr << 23 | reg << 18 | val);
}

/* The machine with its Ethernet connected to @peer, a stream of frames */
static QTestState *eth_init(int *peer, const char *args)
{
    QTestState *qts;
    int fds[2];

    g_assert_cmpint(socketpair(PF_UNIX, SOCK_STREAM, 0, fds), ==, 0);
    qts = qtest_initf("%s -nic socket,fd=%d,mac=52:54:00:52:50:31 %s", MACHINE,
                      fds[1], args);
    close(fds[1]);
    *peer = fds[0];
    return qts;
}

static void eth_frame(uint8_t *frame, uint8_t seed)
{
    memset(frame, 0xff, 6);
    for (int i = 6; i < ETH_LEN; i++) {
        frame[i] = seed + i;
    }
    /* An EtherType, not a length */
    frame[12] = 0x88;
    frame[13] = 0xb5;
}

/* Send the RP1 a frame, which goes over the stream after its length */
static void peer_send(int peer, uint8_t seed)
{
    uint8_t packet[4 + ETH_LEN];

    stl_be_p(packet, ETH_LEN);
    eth_frame(packet + 4, seed);
    g_assert_cmpint(send(peer, packet, sizeof(packet), 0), ==, sizeof(packet));
}

/* The RP1's next frame, past those QEMU announces a migrated NIC with */
static void peer_expect(int peer, uint8_t seed)
{
    uint8_t packet[1600], frame[ETH_LEN];
    uint32_t len;

    do {
        g_assert_cmpint(recv(peer, &len, 4, MSG_WAITALL), ==, 4);
        len = be32_to_cpu(len);
        g_assert_cmpuint(len, <=, sizeof(packet));
        g_assert_cmpint(recv(peer, packet, len, MSG_WAITALL), ==, len);
    } while (lduw_be_p(packet + 12) == 0x8035 /* RARP */);
    eth_frame(frame, seed);
    g_assert_cmpmem(packet, len, frame, sizeof(frame));
}

/* A descriptor with 64-bit addresses, in RAM as the CPU sees it */
static void eth_desc(QTestState *qts, uint64_t desc, uint64_t buf,
                     uint32_t word0, uint32_t word1)
{
    qtest_writel(qts, desc, (uint32_t)buf | word0);
    qtest_writel(qts, desc + 4, word1);
    qtest_writel(qts, desc + 8, buf >> 32);
    qtest_writel(qts, desc + 12, 0);
}

/*
 * Rings of one transmit and two receive descriptors in RAM, with the first
 * receive buffer in RAM and the second in the RP1's SRAM
 */
static void eth_setup(QTestState *qts)
{
    eth_desc(qts, ETH_TX_RING, 0, 0, TX_DESC_USED | TX_DESC_WRAP);
    eth_desc(qts, ETH_RX_RING, PCI_RAM + ETH_RX_BUF, 0, 0);
    eth_desc(qts, ETH_RX_RING + 16, BUS_SRAM + 0x1000, RX_DESC_WRAP, 0);

    gem_writel(qts, GEM_NWCFG, NWCFG_FCS_REMOVE);
    gem_writel(qts, GEM_DMACFG, DMACFG_ADDR_64 | DMACFG_RX_BUF(1536));
    gem_writel(qts, GEM_TXQBASE, ETH_TX_RING);
    gem_writel(qts, GEM_TBQPH, PCI_RAM >> 32);
    gem_writel(qts, GEM_RXQBASE, ETH_RX_RING);
    gem_writel(qts, GEM_RBQPH, PCI_RAM >> 32);
    gem_writel(qts, GEM_IER, GEM_INT_RX | GEM_INT_TX);
    gem_writel(qts, GEM_NWCTRL, NWCTRL_RX | NWCTRL_TX);
}

static void eth_transmit(QTestState *qts, uint8_t seed)
{
    uint8_t frame[ETH_LEN];

    eth_frame(frame, seed);
    qtest_memwrite(qts, ETH_TX_BUF, frame, sizeof(frame));
    eth_desc(qts, ETH_TX_RING, PCI_RAM + ETH_TX_BUF, 0,
             TX_DESC_WRAP | TX_DESC_LAST | ETH_LEN);
    gem_writel(qts, GEM_NWCTRL, NWCTRL_RX | NWCTRL_TX | NWCTRL_TX_START);
}

/* Wait for a frame in the receive descriptor at @desc and the buffer @buf */
static void eth_expect(QTestState *qts, uint64_t desc, uint64_t buf,
                       uint8_t seed)
{
    uint8_t frame[ETH_LEN], got[ETH_LEN];

    for (int i = 0; !(qtest_readl(qts, desc) & RX_DESC_USED); i++) {
        g_assert_cmpint(i, <, 5000);
        g_usleep(1000);
    }
    g_assert_cmphex(qtest_readl(qts, desc + 4) & 0xffff, ==,
                    RX_DESC_WHOLE_FRAME | ETH_LEN);
    eth_frame(frame, seed);
    qtest_memread(qts, buf, got, sizeof(got));
    g_assert_cmpmem(got, sizeof(got), frame, sizeof(frame));
}

/* The time stamp unit counts at the rate it is told, from what it is set to */
static void test_eth_tsu(void)
{
    QTestState *qts;
    int peer;

    qts = eth_init(&peer, "");
    g_assert_true(gem_readl(qts, GEM_DCFG5) & DCFG5_TSU);

    gem_writel(qts, GEM_TSH, 1);
    gem_writel(qts, GEM_TSL, 100);
    gem_writel(qts, GEM_TN, 500);
    /* Stopped until it has an increment */
    qtest_clock_step(qts, 1000);
    g_assert_cmpuint(gem_readl(qts, GEM_TN), ==, 500);

    /* 20 ns, the period of its 50 MHz clock: the time of the machine */
    gem_writel(qts, GEM_TI, 20);
    qtest_clock_step(qts, 2000000000);
    g_assert_cmpuint(gem_readl(qts, GEM_TSH), ==, 1);
    g_assert_cmpuint(gem_readl(qts, GEM_TSL), ==, 102);
    g_assert_cmpuint(gem_readl(qts, GEM_TN), ==, 500);

    /* Back 1000 ns, across a second */
    gem_writel(qts, GEM_TA, BIT(31) | 1000);
    g_assert_cmpuint(gem_readl(qts, GEM_TSL), ==, 101);
    g_assert_cmpuint(gem_readl(qts, GEM_TN), ==, 999999500);
    gem_writel(qts, GEM_TA, 1000);

    /* Half a ns more on each tick, in the sub-ns register: 2.5 % faster */
    gem_writel(qts, GEM_TISUBN, 0x8000);
    gem_writel(qts, GEM_TI, 20);
    qtest_clock_step(qts, 1000000);
    g_assert_cmpuint(gem_readl(qts, GEM_TN), ==, 500 + 1025000);

    qtest_quit(qts);
    close(peer);
}

/* A PTP event message over Ethernet, or with @ptp false any other frame */
static void eth_ts_frame(uint8_t *frame, bool ptp)
{
    eth_frame(frame, 0);
    if (ptp) {
        frame[13] = 0xf7;
        frame[14] = 0;
    }
}

/*
 * The times of frames go in their descriptors: of all sent frames here, and of
 * received PTP events only
 */
static void test_eth_timestamps(void)
{
    /* Six words: address, control, address high, unused, and the time */
    const uint64_t tx = ETH_TX_RING, rx = ETH_RX_RING;
    uint8_t packet[4 + ETH_LEN];
    QTestState *qts;
    int peer;

    qts = eth_init(&peer, "");
    for (int i = 0; i < 2; i++) {
        eth_desc(qts, rx + 24 * i, PCI_RAM + ETH_RX_BUF + 0x800 * i,
                 i ? RX_DESC_WRAP : 0, 0);
    }
    gem_writel(qts, GEM_NWCFG, NWCFG_FCS_REMOVE);
    gem_writel(qts, GEM_DMACFG, DMACFG_ADDR_64 | DMACFG_RX_BUF(1536) |
               DMACFG_TX_EXT | DMACFG_RX_EXT);
    gem_writel(qts, GEM_TXQBASE, ETH_TX_RING);
    gem_writel(qts, GEM_TBQPH, PCI_RAM >> 32);
    gem_writel(qts, GEM_RXQBASE, ETH_RX_RING);
    gem_writel(qts, GEM_RBQPH, PCI_RAM >> 32);
    gem_writel(qts, GEM_TXBDCTRL, TSMODE_ALL);
    gem_writel(qts, GEM_RXBDCTRL, TSMODE_PTP_EVENT);
    /* Second 6 is 2 in the control word's two bits and 1 above them */
    gem_writel(qts, GEM_TSL, 6);
    gem_writel(qts, GEM_TN, 1234);
    gem_writel(qts, GEM_NWCTRL, NWCTRL_RX | NWCTRL_TX);

    eth_transmit(qts, 1);
    peer_expect(peer, 1);
    g_assert_true(qtest_readl(qts, tx + 4) & TX_DESC_TS_VALID);
    g_assert_cmphex(qtest_readl(qts, tx + 16), ==, 2u << 30 | 1234);
    g_assert_cmphex(qtest_readl(qts, tx + 20), ==, 1);

    for (int i = 0; i < 2; i++) {
        stl_be_p(packet, ETH_LEN);
        eth_ts_frame(packet + 4, i == 0);
        g_assert_cmpint(send(peer, packet, sizeof(packet), 0), ==,
                        sizeof(packet));
    }
    for (int i = 0; !(qtest_readl(qts, rx + 24) & RX_DESC_USED); i++) {
        g_assert_cmpint(i, <, 5000);
        g_usleep(1000);
    }
    g_assert_true(qtest_readl(qts, rx) & RX_DESC_TS_VALID);
    g_assert_cmphex(qtest_readl(qts, rx + 16), ==, 2u << 30 | 1234);
    g_assert_cmphex(qtest_readl(qts, rx + 20), ==, 1);
    g_assert_false(qtest_readl(qts, rx + 24) & RX_DESC_TS_VALID);

    qtest_quit(qts);
    close(peer);
}

/* The MAC's identity and address, and the PHY on its MDIO bus */
static void test_eth_phy(void)
{
    QTestState *qts;
    int peer;

    qts = eth_init(&peer, "");
    g_assert_cmphex(gem_readl(qts, GEM_MODID), ==, 0x00070109);
    g_assert_cmphex(gem_readl(qts, GEM_SPADDR1LO), ==, 0x52005452);
    g_assert_cmphex(gem_readl(qts, GEM_SPADDR1HI), ==, 0x3150);

    gem_writel(qts, GEM_NWCTRL, NWCTRL_MDIO);
    g_assert_cmphex(phy_read(qts, PHY_ADDR, 2), ==, 0x600d);
    g_assert_cmphex(phy_read(qts, PHY_ADDR, 3), ==, 0x84a2);
    g_assert_cmphex(phy_read(qts, 0, 2), ==, 0xffff);
    /* The link is up, and gigabit */
    g_assert_cmphex(phy_read(qts, PHY_ADDR, 1) & 0x24, ==, 0x24);
    g_assert_cmphex(phy_read(qts, PHY_ADDR, 10) & 0x3800, ==, 0x3800);
    /* No MMDs, so no register 3.20, the Energy Efficient Ethernet abilities */
    phy_write(qts, PHY_ADDR, 13, 3);
    phy_write(qts, PHY_ADDR, 14, 20);
    phy_write(qts, PHY_ADDR, 13, 0x4003);
    g_assert_cmphex(phy_read(qts, PHY_ADDR, 14), ==, 0);
    qtest_quit(qts);
    close(peer);
}

/* Frames both ways, through RAM and SRAM as the RP1's bus has them */
static void test_eth_frames(void)
{
    QTestState *qts;
    int peer;

    qts = eth_init(&peer, "");
    msix_setup(qts, GEM_IRQ);
    pcie_cfg_writel(qts, MSIX_CFG(GEM_IRQ), MSIX_CFG_ENABLE);
    eth_setup(qts);

    eth_transmit(qts, 1);
    peer_expect(peer, 1);
    g_assert_true(qtest_readl(qts, ETH_TX_RING + 4) & TX_DESC_USED);
    g_assert_cmphex(pcie_cfg_readl(qts, INTSTATL), ==, BIT(GEM_IRQ));
    g_assert_true(msix_fired(qts, GEM_IRQ));
    g_assert_cmphex(gem_readl(qts, GEM_ISR), ==, GEM_INT_TX);
    g_assert_cmphex(pcie_cfg_readl(qts, INTSTATL), ==, 0);

    peer_send(peer, 2);
    eth_expect(qts, ETH_RX_RING, ETH_RX_BUF, 2);
    g_assert_true(msix_fired(qts, GEM_IRQ));
    g_assert_cmphex(gem_readl(qts, GEM_ISR), ==, GEM_INT_RX);
    peer_send(peer, 3);
    eth_expect(qts, ETH_RX_RING + 16, RP1_SRAM + 0x1000, 3);

    /* Without the function's Bus Master bit, the MAC cannot reach RAM */
    cfg_writel(qts, 0x04, 0x2);
    eth_transmit(qts, 4);
    g_assert_false(qtest_readl(qts, ETH_TX_RING + 4) & TX_DESC_USED);
    cfg_writel(qts, 0x04, 0x6);
    eth_transmit(qts, 5);
    peer_expect(peer, 5);
    qtest_quit(qts);
    close(peer);
}

static void migrate(QTestState *src, QTestState *dst)
{
    g_autofree char *file = g_strdup_printf("%s/rp1-%d.mig", g_get_tmp_dir(),
                                            getpid());
    g_autofree char *out = g_strdup_printf("exec:cat > %s", file);
    g_autofree char *in = g_strdup_printf("exec:cat %s", file);

    qtest_qmp_assert_success(src, "{ 'execute': 'migrate',"
                             "  'arguments': { 'uri': %s } }", out);
    wait_for_migration(src);
    qtest_qmp_assert_success(dst, "{ 'execute': 'migrate-incoming',"
                             "  'arguments': { 'uri': %s } }", in);
    wait_for_migration(dst);
    unlink(file);
}

/* The MAC goes on with the descriptor it had read before a migration */
static void test_eth_migrate(void)
{
    QTestState *src, *dst;
    int src_peer, dst_peer;

    src = eth_init(&src_peer, "");
    dst = eth_init(&dst_peer, "-incoming defer");
    eth_setup(src);
    peer_send(src_peer, 1);
    eth_expect(src, ETH_RX_RING, ETH_RX_BUF, 1);
    migrate(src, dst);
    qtest_quit(src);
    close(src_peer);

    peer_send(dst_peer, 2);
    eth_expect(dst, ETH_RX_RING + 16, RP1_SRAM + 0x1000, 2);
    eth_transmit(dst, 3);
    peer_expect(dst_peer, 3);
    qtest_quit(dst);
    close(dst_peer);
}

typedef struct RP1Usb {
    QTestState *qts;
    int n;
    uint64_t oper, runtime, doorbell;
    int cmd, ep0, event[2];
} RP1Usb;

static void usb_writeq(RP1Usb *u, uint64_t addr, uint64_t val)
{
    qtest_writel(u->qts, addr, val);
    qtest_writel(u->qts, addr + 4, val >> 32);
}

static void usb_trb(RP1Usb *u, uint64_t addr, uint64_t param, uint32_t status,
                    uint32_t control)
{
    qtest_writeq(u->qts, addr, param);
    qtest_writel(u->qts, addr + 8, status);
    qtest_writel(u->qts, addr + 12, control | TRB_C);
}

/*
 * The next event of interrupter @v, whose message must have come: it is an
 * edge-triggered source, so the driver only clears IMAN.IP. Returns its slot.
 */
static int usb_event(RP1Usb *u, int v, uint32_t type)
{
    uint64_t trb = USB_EVENT_RING(v) + 16 * u->event[v]++;
    uint32_t control = qtest_readl(u->qts, trb + 12);

    g_assert_cmpint(u->event[v], <, XHCI_RING_TRBS);
    g_assert_true(control & TRB_C);
    g_assert_cmphex(control & TRB_TYPE_MASK, ==, type);
    g_assert_cmphex(qtest_readl(u->qts, trb + 8) & 0xff000000, ==,
                    TRB_SUCCESS);
    g_assert_true(msix_fired(u->qts, USB_IRQ(u->n) + v));
    qtest_writel(u->qts, u->runtime + XHCI_IMAN(v), IMAN_IP | IMAN_IE);
    usb_writeq(u, u->runtime + XHCI_ERDP(v), (PCI_RAM + trb + 16) | ERDP_EHB);
    g_assert_false(msix_fired(u->qts, USB_IRQ(u->n) + v));
    return control >> 24;
}

static int usb_command(RP1Usb *u, uint64_t param, uint32_t control)
{
    usb_trb(u, USB_CMD_RING + 16 * u->cmd++, param, 0, control);
    qtest_writel(u->qts, u->doorbell, 0);
    return usb_event(u, 0, TRB_COMMAND_EVENT);
}

/* Start controller @n, its first two interrupters with a ring of events each */
static void usb_start(RP1Usb *u, QTestState *qts, int n)
{
    uint64_t base = USB(n);

    *u = (RP1Usb) { .qts = qts, .n = n };
    u->oper = base + qtest_readb(qts, base + XHCI_CAPLENGTH);
    u->runtime = base + qtest_readl(qts, base + XHCI_RTSOFF);
    u->doorbell = base + qtest_readl(qts, base + XHCI_DBOFF);

    qtest_writel(qts, u->oper + XHCI_CONFIG, 1);
    usb_writeq(u, u->oper + XHCI_DCBAAP, PCI_RAM + USB_DCBAA);
    usb_writeq(u, u->oper + XHCI_CRCR, (PCI_RAM + USB_CMD_RING) | TRB_C);
    for (int v = 0; v < 2; v++) {
        msix_setup(qts, USB_IRQ(n) + v);
        pcie_cfg_writel(qts, MSIX_CFG(USB_IRQ(n) + v), MSIX_CFG_ENABLE);
        qtest_writeq(qts, USB_ERST(v), PCI_RAM + USB_EVENT_RING(v));
        qtest_writel(qts, USB_ERST(v) + 8, XHCI_RING_TRBS);
        qtest_writel(qts, u->runtime + XHCI_ERSTSZ(v), 1);
        /*
         * A DWC3 reads the segment table as the low half of its address is
         * written: write that last for one, and both at once for the other
         */
        if (v) {
            qtest_writeq(qts, u->runtime + XHCI_ERSTBA(v),
                         PCI_RAM + USB_ERST(v));
        } else {
            qtest_writel(qts, u->runtime + XHCI_ERSTBA(v) + 4, PCI_RAM >> 32);
            qtest_writel(qts, u->runtime + XHCI_ERSTBA(v), USB_ERST(v));
        }
        usb_writeq(u, u->runtime + XHCI_ERDP(v), PCI_RAM + USB_EVENT_RING(v));
        qtest_writel(qts, u->runtime + XHCI_IMAN(v), IMAN_IE);
    }
}

/* What each controller says it is */
static void test_usb_config(void)
{
    QTestState *qts = qtest_init(MACHINE);

    for (int n = 0; n < 2; n++) {
        /* Three ports, four interrupters, 64 slots */
        g_assert_cmphex(qtest_readl(qts, USB(n) + XHCI_HCSPARAMS1), ==,
                        0x03000440);
        g_assert_cmphex(qtest_readl(qts, USB(n) + DWC3_GSNPSID) >> 16, ==,
                        0x5533);
    }
    qtest_quit(qts);
}

/* Read a keyboard's device descriptor, with interrupts from interrupter 1 */
static void test_usb_transfer(void)
{
    /* GET_DESCRIPTOR of the device's 18 bytes, and what they start with */
    const uint64_t setup = 0x0012000001000680ULL;
    const uint8_t expected[] = { 18, 1 };
    uint8_t got[sizeof(expected)];
    const uint32_t target = 1 << 22;
    const int port = 2;
    QTestState *qts;
    RP1Usb u;
    int slot;

    qts = qtest_init(MACHINE " -device usb-kbd,bus=usb-bus.1,port=2");
    usb_start(&u, qts, 1);
    qtest_writel(qts, u.oper + XHCI_USBCMD, USBCMD_RS | USBCMD_INTE);

    /* Port 1 is the USB 3.0 one, so the bus's second port is the third */
    g_assert_true(qtest_readl(qts, u.oper + XHCI_PORTSC(port + 1)) &
                  PORTSC_CCS);
    qtest_writel(qts, u.oper + XHCI_PORTSC(port + 1), PORTSC_PP | PORTSC_PR);
    while (qtest_readl(qts, USB_EVENT_RING(0) + 16 * u.event[0] + 12) & TRB_C) {
        u.event[0]++;
    }
    qtest_writel(qts, u.runtime + XHCI_IMAN(0), IMAN_IP | IMAN_IE);
    usb_writeq(&u, u.runtime + XHCI_ERDP(0),
               (PCI_RAM + USB_EVENT_RING(0) + 16 * u.event[0]) | ERDP_EHB);
    msix_fired(qts, USB_IRQ(1));

    slot = usb_command(&u, 0, TRB_ENABLE_SLOT);
    qtest_writeq(qts, USB_DCBAA + 8 * slot, PCI_RAM + USB_DEVICE_CTX);
    /* Contexts for the slot and endpoint 0 */
    qtest_writel(qts, USB_INPUT_CTX + 0x04, 0x3);
    qtest_writel(qts, USB_INPUT_CTX + 0x20, 1 << 27);
    qtest_writel(qts, USB_INPUT_CTX + 0x24, (port + 1) << 16);
    qtest_writel(qts, USB_INPUT_CTX + 0x44, 64 << 16 | 4 << 3);
    qtest_writeq(qts, USB_INPUT_CTX + 0x48, (PCI_RAM + USB_EP0_RING) | TRB_C);
    usb_command(&u, PCI_RAM + USB_INPUT_CTX, TRB_ADDRESS_DEVICE | slot << 24);

    for (int i = 0; i < 2; i++) {
        /* The first time to RAM, then to the RP1's SRAM */
        uint64_t trb = USB_EP0_RING + 48 * i;

        usb_trb(&u, trb, setup, target | 8, TRB_SETUP | TRB_IDT | 3 << 16);
        usb_trb(&u, trb + 16, i ? BUS_SRAM : PCI_RAM + USB_BUF, target | 18,
                TRB_DATA | TRB_DIR_IN);
        usb_trb(&u, trb + 32, 0, target, TRB_STATUS | TRB_IOC);
        qtest_writel(qts, u.doorbell + 4 * slot, 1);
        g_assert_cmpint(usb_event(&u, 1, TRB_TRANSFER_EVENT), ==, slot);
        qtest_memread(qts, i ? RP1_SRAM : USB_BUF, got, sizeof(got));
        g_assert_cmpmem(got, sizeof(got), expected, sizeof(expected));
    }
    g_assert_false(msix_fired(qts, USB_IRQ(1)));
    qtest_quit(qts);
}

/* A vector waiting for its IACK still waits after a migration */
static void test_migrate(void)
{
    QTestState *src = qtest_init(MACHINE), *dst;
    const int n = 6;

    msix_setup(src, n);
    qtest_writel(src, RP1_SRAM + 0x100, 0xfeedface);
    qtest_writel(src, CLOCKS + CLK_PWM0 + 4, 50);
    qtest_writel(src, PAD(5), PAD_IE | PAD_PULL_UP);
    gpio_drive(src, 5, 0);
    adc_set(src, "input2", 1650);
    qtest_writel(src, ADC_FCS, ADC_FCS_EN);
    qtest_writel(src, ADC_CS, ADC_CS_EN | ADC_CS_START_ONCE |
                 ADC_CS_AINSEL(2));
    qtest_writel(src, PWM(1) + PWM_CHAN_RANGE(1), 4);
    qtest_writel(src, PWM(1) + PWM_CHAN_DUTY(1), 1);
    qtest_writel(src, PWM(1) + PWM_CHAN_CTRL(1), 1);
    qtest_writel(src, PWM(1) + PWM_GLOBAL_CTRL, PWM_SET_UPDATE | BIT(1));
    qtest_writel(src, SDIO_CFG(0) + SDIO_CFG_LOCAL, 9);
    pcie_cfg_writel(src, MSIX_CFG(n), MSIX_CFG_ENABLE | MSIX_CFG_IACK_EN);
    set_line(src, n, 1);
    g_assert_true(msix_fired(src, n));
    dst = qtest_initf("%s -incoming defer", MACHINE);
    migrate(src, dst);
    qtest_quit(src);

    g_assert_cmphex(qtest_readl(dst, RP1_SRAM + 0x100), ==, 0xfeedface);
    g_assert_cmphex(qtest_readl(dst, CLOCKS + CLK_PWM0 + 4), ==, 50);
    /* The pin saw a rising and a falling edge, and is still held low */
    g_assert_cmphex(qtest_readl(dst, GPIO_STATUS(5)) & 0x3f00000, ==,
                    EDGE_HIGH | EDGE_LOW | LEVEL_LOW | 0x3000000);
    g_assert_cmphex(qtest_readl(dst, RIO_IN), ==, 0);
    gpio_drive(dst, 5, -1);
    g_assert_cmphex(qtest_readl(dst, RIO_IN), ==, BIT(5));
    g_assert_cmpuint(qtest_readl(dst, ADC_FIFO), ==, 2048);
    g_assert_cmpuint(adc_convert(dst, 2), ==, 2048);
    assert_duty(dst, 1, 1, 250000);
    g_assert_cmphex(qtest_readl(dst, SDIO_CFG(0) + SDIO_CFG_NDIV), ==,
                    10 << 20 | 1 << 16);
    g_assert_cmphex(pcie_cfg_readl(dst, INTSTATL), ==, BIT(n));
    g_assert_false(msix_fired(dst, n));
    pcie_cfg_writel(dst, LINUX_SET + MSIX_CFG(n), MSIX_CFG_IACK);
    g_assert_true(msix_fired(dst, n));
    qtest_quit(dst);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/rp1/config", test_config);
    qtest_add_func("/rp1/map", test_map);
    qtest_add_func("/rp1/pcie-cfg", test_pcie_cfg);
    qtest_add_func("/rp1/msix/edge", test_msix_edge);
    qtest_add_func("/rp1/msix/level", test_msix_level);
    qtest_add_func("/rp1/msix/pending", test_msix_pending);
    qtest_add_func("/rp1/reset", test_reset);
    qtest_add_func("/rp1/clocks", test_clocks);
    qtest_add_func("/rp1/gpio/reset-values", test_gpio_reset_values);
    qtest_add_func("/rp1/gpio/output", test_gpio_output);
    qtest_add_func("/rp1/gpio/input", test_gpio_input);
    qtest_add_func("/rp1/gpio/irq", test_gpio_irq);
    qtest_add_func("/rp1/uarts", test_uarts);
    qtest_add_func("/rp1/i2c/config", test_i2c_config);
    qtest_add_func("/rp1/i2c/transfer", test_i2c_transfer);
    qtest_add_func("/rp1/i2c/nack", test_i2c_nack);
    qtest_add_func("/rp1/i2c/short-address", test_i2c_short_address);
    qtest_add_func("/rp1/adc/single", test_adc_single);
    qtest_add_func("/rp1/adc/fifo", test_adc_fifo);
    qtest_add_func("/rp1/pwm", test_pwm);
    qtest_add_func("/rp1/sdio", test_sdio);
    qtest_add_func("/rp1/spi/config", test_spi_config);
    qtest_add_func("/rp1/spi/fifo", test_spi_fifo);
    qtest_add_func("/rp1/spi/flash", test_spi_flash);
    qtest_add_func("/rp1/spi/gpio-cs", test_spi_gpio_cs);
    qtest_add_func("/rp1/eth/phy", test_eth_phy);
    qtest_add_func("/rp1/eth/frames", test_eth_frames);
    qtest_add_func("/rp1/eth/migrate", test_eth_migrate);
    qtest_add_func("/rp1/eth/tsu", test_eth_tsu);
    qtest_add_func("/rp1/eth/timestamps", test_eth_timestamps);
    qtest_add_func("/rp1/usb/config", test_usb_config);
    qtest_add_func("/rp1/usb/transfer", test_usb_transfer);
    qtest_add_func("/rp1/migrate", test_migrate);

    return g_test_run();
}
