//
// Copyright (c) 2026 Baochip contributors
// SPDX-License-Identifier: Apache-2.0
//

using System;
using Antmicro.Renode.Core;
using Antmicro.Renode.Core.Structure.Registers;
using Antmicro.Renode.Exceptions;
using Antmicro.Renode.Logging;
using Antmicro.Renode.Peripherals.Bus;
using Antmicro.Renode.Time;

namespace Antmicro.Renode.Peripherals.Analog
{
    // The ADC of the uDMA of the bao1x: a 10-bit converter of the voltage of one of four
    // pins or of the temperature sensor, and the receive channel of the uDMA that stores
    // its results.
    //
    // While the channel runs, the ADC converts once every adc_data_count + 1 cycles of its
    // clock, which is the clock of the peripheral divided by 2 * (adc_clkfd + 1), and the
    // uDMA stores each result as a word. The channel stops and gives its event when it has
    // moved the bytes it was started for.
    //
    // SetDefaultValue gives the voltage of a pin, and Temperature that of the sensor.
    public class Bao1xAdc : BasicDoubleWordPeripheral, IKnownSize
    {
        public Bao1xAdc(IMachine machine, long frequency, decimal analogSupplyVoltage = 3.3m) : base(machine)
        {
            this.frequency = frequency;
            this.analogSupplyVoltage = analogSupplyVoltage;
            sysbus = machine.GetSystemBus(this);
            IRQ = new GPIO();
            DefineRegisters();
            Reset();
        }

        public override void Reset()
        {
            base.Reset();
            enabled = false;
            pending = false;
            currentAddress = 0;
            bytesLeft = 0;
            generation++;
            IRQ.Unset();
        }

        // The voltage of the pin of one channel, or of the pins of all of them
        public void SetDefaultValue(decimal valueInMV, int? channel = null)
        {
            if(channel != null && (channel < 0 || channel >= InputCount))
            {
                throw new RecoverableException($"Channel must be between 0 and {InputCount - 1}");
            }

            for(var i = 0; i < InputCount; i++)
            {
                if(channel == null || channel == i)
                {
                    inputVoltage[i] = valueInMV / 1000m;
                }
            }
        }

        public GPIO IRQ { get; }

        // Junction temperature in degrees Celsius
        public decimal Temperature { get; set; } = 25m;

        public long Size => 0x1000;

        private void DefineRegisters()
        {
            Registers.RxAddress.Define(this)
                .WithValueField(0, 32, name: "RX_SADDR",
                    valueProviderCallback: _ => enabled ? currentAddress : 0,
                    writeCallback: (_, value) => startAddress = (uint)value);

            Registers.RxSize.Define(this)
                .WithValueField(0, 20, name: "RX_SIZE",
                    valueProviderCallback: _ => bytesLeft,
                    writeCallback: (_, value) => size = (uint)value)
                .WithReservedBits(20, 12);

            Registers.RxConfiguration.Define(this)
                .WithFlag(0, out continuous, name: "CONTINUOUS")
                .WithValueField(1, 2, FieldMode.Read, name: "DATASIZE", valueProviderCallback: _ => 2)
                .WithReservedBits(3, 1)
                .WithFlag(4, name: "EN", valueProviderCallback: _ => enabled)
                .WithFlag(5, name: "PENDING_CLR", valueProviderCallback: _ => pending)
                .WithReservedBits(6, 26)
                .WithWriteCallback((_, value) =>
                {
                    if((value & ClearBit) != 0)
                    {
                        StopTransfer();
                    }
                    else if((value & EnableBit) != 0)
                    {
                        StartTransfer();
                    }
                });

            Registers.Control.Define(this)
                .WithFlag(0, name: "bandgap_chopper_en")
                .WithFlag(1, out temperatureBufferEnabled, name: "temperature_buffer_en")
                .WithFlag(2, out bandgapBufferEnabled, name: "bandgap_buffer_en")
                .WithFlag(3, out externalBufferEnabled, name: "external_buffer_en")
                .WithFlag(4, name: "temperature_voltage_sel")
                .WithFlag(5, name: "temperature_filter_bypass")
                .WithFlag(6, name: "bandgap_filter_bypass")
                .WithFlag(7, name: "ana_reg_7")
                .WithValueField(8, 5, out dataCount, name: "adc_data_count")
                .WithFlag(13, out bandgapEnabled, name: "adc_tsen_en")
                .WithFlag(14, out converterEnabled, name: "adc_en")
                .WithFlag(15, out resetReleased, name: "adc_rstn")
                .WithValueField(16, 8, out clockDivider, name: "adc_clkfd")
                .WithValueField(24, 2, out source, name: "adc_sel")
                .WithValueField(26, 2, out input, name: "adc_vin_sel")
                .WithValueField(28, 2, name: "tsen_clksel")
                .WithReservedBits(30, 2);
        }

        private void StartTransfer()
        {
            if(enabled)
            {
                // A transfer that is asked for while one runs follows it
                pending = true;
                return;
            }

            LoadTransfer();
            if(bytesLeft == 0)
            {
                this.Log(LogLevel.Warning, "Transfer of no bytes");
                return;
            }
            enabled = true;
            ScheduleConversion();
        }

        private void StopTransfer()
        {
            enabled = false;
            pending = false;
            bytesLeft = 0;
            generation++;
        }

        private void LoadTransfer()
        {
            currentAddress = startAddress;
            bytesLeft = size;
        }

        private void ScheduleConversion()
        {
            // The ADC clock, and the cycles from one start of a conversion to the next
            var clock = (ulong)frequency / (2 * (clockDivider.Value + 1));
            var cycles = dataCount.Value + 1;
            var mine = generation;

            machine.ScheduleAction(TimeInterval.FromNanoseconds(cycles * 1000000000 / clock), _ =>
            {
                if(mine == generation)
                {
                    Convert();
                }
            });
        }

        private void Convert()
        {
            if(!resetReleased.Value || !converterEnabled.Value || !bandgapEnabled.Value)
            {
                this.Log(LogLevel.Warning, "The uDMA waits for a result, but the ADC is not enabled");
                return;
            }

            var count = Math.Min(bytesLeft, WordSize);
            var bytes = BitConverter.GetBytes(Sample());
            sysbus.WriteBytes(bytes, currentAddress, 0, count);
            currentAddress += count;
            bytesLeft -= count;

            if(bytesLeft == 0)
            {
                if(continuous.Value || pending)
                {
                    pending = false;
                    LoadTransfer();
                }
                else
                {
                    enabled = false;
                }
                IRQ.Blink();
            }

            if(enabled)
            {
                ScheduleConversion();
            }
        }

        private uint Sample()
        {
            decimal voltage;

            switch(source.Value)
            {
            case SourceTemperature:
                if(!temperatureBufferEnabled.Value)
                {
                    this.Log(LogLevel.Warning, "Conversion of the temperature without its buffer");
                    return 0;
                }
                // Linear between the typical results at -40 and 125 degrees Celsius
                return Clamp(627m - (Temperature + 40m) * 281m / 165m);
            case SourceExternal:
                if(!externalBufferEnabled.Value)
                {
                    this.Log(LogLevel.Warning, "Conversion of a pin without the buffer of the external voltage");
                    return 0;
                }
                voltage = inputVoltage[input.Value];
                break;
            default:
                this.Log(LogLevel.Warning, "Unknown source of the ADC: {0}", source.Value);
                return 0;
            }

            var reference = bandgapBufferEnabled.Value ? BandgapVoltage : analogSupplyVoltage;
            return Clamp(voltage / reference * MaxSample);
        }

        private static uint Clamp(decimal sample)
        {
            return (uint)Math.Max(0m, Math.Min(MaxSample, Math.Round(sample)));
        }

        private IFlagRegisterField continuous;
        private IFlagRegisterField temperatureBufferEnabled;
        private IFlagRegisterField bandgapBufferEnabled;
        private IFlagRegisterField externalBufferEnabled;
        private IFlagRegisterField bandgapEnabled;
        private IFlagRegisterField converterEnabled;
        private IFlagRegisterField resetReleased;
        private IValueRegisterField dataCount;
        private IValueRegisterField clockDivider;
        private IValueRegisterField source;
        private IValueRegisterField input;

        private bool enabled;
        private bool pending;
        private uint startAddress;
        private uint size;
        private uint currentAddress;
        private uint bytesLeft;
        private ulong generation;

        private readonly decimal[] inputVoltage = new decimal[InputCount];
        private readonly long frequency;
        private readonly decimal analogSupplyVoltage;
        private readonly IBusController sysbus;

        private const int InputCount = 4;
        private const uint WordSize = 4;
        private const uint EnableBit = 1u << 4;
        private const uint ClearBit = 1u << 5;
        private const ulong SourceTemperature = 0;
        private const ulong SourceExternal = 1;
        private const decimal BandgapVoltage = 1.208m;
        private const decimal MaxSample = 1023m;

        private enum Registers
        {
            RxAddress = 0x00,
            RxSize = 0x04,
            RxConfiguration = 0x08,
            Control = 0x10,
        }
    }
}
