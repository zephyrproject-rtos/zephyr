//
// Copyright (c) 2026 Baochip contributors
// SPDX-License-Identifier: Apache-2.0
//

using Antmicro.Renode.Core;
using Antmicro.Renode.Core.Structure.Registers;
using Antmicro.Renode.Logging;

namespace Antmicro.Renode.Peripherals.Miscellaneous
{
    // The clock generator of the bao1x: the selection of the sources of its clocks, the
    // dividers and the gates of the clocks, the frequency sensors, and the settings of the
    // PLL. The model keeps the settings and works out the frequencies that the sensors
    // report from them: the top clock is the system clock, or N / M times the system clock
    // divided by the two dividers of the first output of the PLL, and a clock is the top
    // clock times (divider + 1) / 256. No frequency of the emulation follows the settings,
    // and the clock skipping, the low power modes and the one-way register are not
    // modelled. The registers reset to what the chip resets them to; a board that starts
    // code after a bootloader sets them to what the bootloader leaves.
    public class Bao1x_CGU : BasicDoubleWordPeripheral, IKnownSize
    {
        public Bao1x_CGU(IMachine machine, ulong oscillatorFrequency = 32000000,
            ulong crystalFrequency = 48000000) : base(machine)
        {
            this.oscillatorFrequency = oscillatorFrequency;
            this.crystalFrequency = crystalFrequency;

            Registers.Security.Define(this, 0x8000)
                .WithValueField(0, 32, name: "cgusec");
            Registers.LowPower.Define(this)
                .WithValueField(0, 32, name: "cgulp");
            Registers.Seed.Define(this)
                .WithValueField(0, 32, name: "cguseed");
            Registers.SeedAction.Define(this)
                .WithValueField(0, 32, FieldMode.Write, name: "cguseedar");

            Registers.TopSelect.Define(this)
                .WithFlag(0, out topFromPll, name: "nm")
                .WithFlag(1, name: "lp")
                .WithReservedBits(2, 30);
            for(var i = 0; i < Dividers; i++)
            {
                (Registers.DividerFclk + 4 * i).Define(this, i == Dividers - 1 ? 0x0F0Fu : 0x7F7Fu)
                    .WithValueField(0, 8, out divider[i], name: "fd")
                    .WithValueField(8, 24, name: "fdlp_mincycle");
            }
            Registers.Set.Define(this)
                .WithValueField(0, 32, FieldMode.Write, name: "cguset", writeCallback: (_, value) =>
                {
                    if(value != CommitValue)
                    {
                        this.Log(LogLevel.Warning, "0x{0:X} written to CGUSET takes no setting", value);
                    }
                });
            Registers.SystemSelect.Define(this)
                .WithFlag(0, out systemFromCrystal, name: "sel")
                .WithReservedBits(1, 31);
            Registers.DividerPke.Define(this, 0xFF)
                .WithValueField(0, 8, out dividerPke, name: "fd")
                .WithReservedBits(8, 24);
            Registers.DividerAoRam.Define(this, 0x0F0F)
                .WithValueField(0, 8, out dividerAoRam, name: "fd")
                .WithValueField(8, 24, name: "mincycle");
            Registers.DividerPer.Define(this, 0xFFFFFF)
                .WithValueField(0, 8, out dividerPer, name: "fd")
                .WithValueField(8, 24, name: "fdlp_mincycle");

            // The sensors report in MHz, as they do with the reference register at the
            // frequency of the system clock
            Registers.SensorFclkPke.Define(this)
                .WithValueField(0, 16, FieldMode.Read, name: "clkpke",
                    valueProviderCallback: _ => MHz(Divided(PkeFrequency, dividerPke)))
                .WithValueField(16, 16, FieldMode.Read, name: "fclk",
                    valueProviderCallback: _ => MHz(Divided(TopFrequency, divider[0])));
            Registers.SensorAo.Define(this)
                .WithValueField(0, 16, FieldMode.Read, name: "clkaoram",
                    valueProviderCallback: _ => MHz(Divided(TopFrequency, dividerAoRam) / 2))
                .WithValueField(16, 16, FieldMode.Read, name: "clkao",
                    valueProviderCallback: _ => MHz(Divided(TopFrequency, divider[Dividers - 1]) / 2));
            Registers.SensorSystem.Define(this)
                .WithValueField(0, 16, FieldMode.Read, name: "xtal",
                    valueProviderCallback: _ => MHz(this.crystalFrequency))
                .WithValueField(16, 16, FieldMode.Read, name: "osc",
                    valueProviderCallback: _ => MHz(this.oscillatorFrequency));
            Registers.SensorPll.Define(this)
                .WithValueField(0, 16, FieldMode.Read, name: "output1",
                    valueProviderCallback: _ => MHz(PkeFrequency))
                .WithValueField(16, 16, FieldMode.Read, name: "output0",
                    valueProviderCallback: _ => MHz(PllFrequency(pllQ0, pllQ1)));
            Registers.SensorValid.Define(this)
                .WithValueField(0, 32, FieldMode.Read, name: "cgufsvld",
                    valueProviderCallback: _ => SensorsValid);
            Registers.SensorReference.Define(this, 0x30)
                .WithValueField(0, 32, name: "cgufscr");

            for(var i = 0; i < GateGroups; i++)
            {
                (Registers.GateAclk + 4 * i).Define(this, 0xFF)
                    .WithValueField(0, 8, name: "gate")
                    .WithReservedBits(8, 24);
            }

            Registers.IpAction.Define(this)
                .WithValueField(0, 32, FieldMode.Write, name: "ipcar");
            Registers.IpEnable.Define(this, 0x1)
                .WithValueField(0, 32, name: "ipcen");
            Registers.IpLowPower.Define(this, 0x1)
                .WithValueField(0, 32, name: "ipclpen");
            Registers.IpOscillator.Define(this)
                .WithValueField(0, 32, name: "ipcosc");
            Registers.PllMn.Define(this)
                .WithValueField(0, 12, out pllN, name: "n")
                .WithValueField(12, 5, out pllM, name: "m")
                .WithReservedBits(17, 15);
            Registers.PllFraction.Define(this, 0xFF)
                .WithValueField(0, 25, name: "frac")
                .WithReservedBits(25, 7);
            Registers.PllQ.Define(this)
                .WithValueField(0, 3, out pllQ0, name: "pll0_q0")
                .WithReservedBits(3, 1)
                .WithValueField(4, 3, out pllQ1, name: "pll0_q1")
                .WithReservedBits(7, 1)
                .WithValueField(8, 3, out pkeQ0, name: "pll1_q0")
                .WithReservedBits(11, 1)
                .WithValueField(12, 3, out pkeQ1, name: "pll1_q1")
                .WithReservedBits(15, 17);
            Registers.IpControl.Define(this, 0x53)
                .WithValueField(0, 32, name: "ipccr");
        }

        public long Size => 0x100;

        // The frequency of the top clock, of which the clocks of the SoC are fractions
        public ulong TopFrequency => topFromPll.Value ? PllFrequency(pllQ0, pllQ1) : SystemFrequency;

        // The frequency of the clock of the peripherals of the uDMA
        public ulong PeripheralFrequency => Divided(TopFrequency, dividerPer) / 2;

        // The frequency of the output of the PLL for the public key engine
        public ulong PkeFrequency => PllFrequency(pkeQ0, pkeQ1);

        private static ulong MHz(ulong frequency)
        {
            return frequency / 1000000;
        }

        private ulong Divided(ulong frequency, IValueRegisterField field)
        {
            return field.Value == 0 ? 0 : frequency * (field.Value + 1) / 256;
        }

        private ulong PllFrequency(IValueRegisterField q0, IValueRegisterField q1)
        {
            if(pllM.Value == 0)
            {
                return 0;
            }
            return SystemFrequency * pllN.Value / pllM.Value / ((q0.Value + 1) * (q1.Value + 1));
        }

        private ulong SystemFrequency => systemFromCrystal.Value ? crystalFrequency : oscillatorFrequency;

        private IFlagRegisterField topFromPll;
        private IFlagRegisterField systemFromCrystal;
        private IValueRegisterField dividerPke;
        private IValueRegisterField dividerAoRam;
        private IValueRegisterField dividerPer;
        private IValueRegisterField pllN;
        private IValueRegisterField pllM;
        private IValueRegisterField pllQ0;
        private IValueRegisterField pllQ1;
        private IValueRegisterField pkeQ0;
        private IValueRegisterField pkeQ1;

        private readonly IValueRegisterField[] divider = new IValueRegisterField[Dividers];
        private readonly ulong oscillatorFrequency;
        private readonly ulong crystalFrequency;

        // FCLK, ACLK, HCLK, ICLK, PCLK and the clock of the always-on domain
        private const int Dividers = 6;
        private const int GateGroups = 4;
        private const uint CommitValue = 0x32;
        private const uint SensorsValid = 0xFF;

        private enum Registers
        {
            Security = 0x00,
            LowPower = 0x04,
            Seed = 0x08,
            SeedAction = 0x0C,
            TopSelect = 0x10,
            DividerFclk = 0x14,
            Set = 0x2C,
            SystemSelect = 0x30,
            DividerPke = 0x34,
            DividerAoRam = 0x38,
            DividerPer = 0x3C,
            SensorFclkPke = 0x40,
            SensorAo = 0x44,
            SensorSystem = 0x48,
            SensorPll = 0x4C,
            SensorValid = 0x50,
            SensorReference = 0x54,
            GateAclk = 0x60,
            IpAction = 0x90,
            IpEnable = 0x94,
            IpLowPower = 0x98,
            IpOscillator = 0x9C,
            PllMn = 0xA0,
            PllFraction = 0xA4,
            PllQ = 0xA8,
            IpControl = 0xAC,
        }
    }
}
