//
// Copyright (c) 2026 Baochip contributors
// SPDX-License-Identifier: Apache-2.0
//

using Antmicro.Renode.Core;
using Antmicro.Renode.Core.Structure.Registers;
using Antmicro.Renode.Logging;
using Antmicro.Renode.Peripherals.Bus;
using Antmicro.Renode.Time;

namespace Antmicro.Renode.Peripherals.UART
{
    // A UART of the uDMA of the bao1x. It sends the bytes of a buffer that its transmit
    // channel is given. What it receives goes to the buffer of its receive channel or, with
    // polling or the interrupt for a received character enabled, to a data register that
    // gives one byte for each read while the valid register tells that there is one.
    //
    // The bytes of a buffer appear at once, and the transmit channel then stays busy for the
    // time that they take at the baud rate. Framing is not modelled, so that there are no
    // errors, and a channel does not queue a second buffer behind the one that it works on.
    public class Bao1xUart : UARTBase, IDoubleWordPeripheral, IKnownSize
    {
        public Bao1xUart(IMachine machine, long frequency = 100000000) : base(machine)
        {
            this.frequency = frequency;
            RxIRQ = new GPIO();
            TxIRQ = new GPIO();
            RxCharIRQ = new GPIO();
            ErrorIRQ = new GPIO();
            registers = new DoubleWordRegisterCollection(this);

            Registers.RxAddress.Define(registers)
                .WithValueField(0, 32, valueProviderCallback: _ => rxAddress + rxDone,
                    writeCallback: (_, value) => rxAddress = (uint)value, name: "RX_SADDR");

            Registers.RxSize.Define(registers)
                .WithValueField(0, 20, valueProviderCallback: _ => rxSize - rxDone,
                    writeCallback: (_, value) => rxSize = (uint)value, name: "RX_SIZE")
                .WithReservedBits(20, 12);

            Registers.RxConfig.Define(registers)
                .WithFlag(0, out rxContinuous, name: "CONTINUOUS")
                .WithReservedBits(1, 3)
                .WithFlag(4, valueProviderCallback: _ => rxActive, writeCallback: (_, value) =>
                {
                    if(value)
                    {
                        rxActive = true;
                        rxDone = 0;
                        Receive();
                    }
                }, name: "EN")
                .WithFlag(5, FieldMode.Read, valueProviderCallback: _ => false, name: "PENDING")
                .WithFlag(6, FieldMode.Write, writeCallback: (_, value) =>
                {
                    if(value)
                    {
                        rxActive = false;
                        rxDone = 0;
                    }
                }, name: "CLR")
                .WithReservedBits(7, 25);

            Registers.TxAddress.Define(registers)
                .WithValueField(0, 32, valueProviderCallback: _ => txAddress,
                    writeCallback: (_, value) => txAddress = (uint)value, name: "TX_SADDR");

            Registers.TxSize.Define(registers)
                .WithValueField(0, 20, valueProviderCallback: _ => 0,
                    writeCallback: (_, value) => txSize = (uint)value, name: "TX_SIZE")
                .WithReservedBits(20, 12);

            Registers.TxConfig.Define(registers)
                .WithFlag(0, out txContinuous, name: "CONTINUOUS")
                .WithReservedBits(1, 3)
                .WithFlag(4, valueProviderCallback: _ => TxBusy, writeCallback: (_, value) =>
                {
                    if(value)
                    {
                        Transmit();
                    }
                }, name: "EN")
                .WithFlag(5, FieldMode.Read, valueProviderCallback: _ => false, name: "PENDING")
                .WithFlag(6, FieldMode.Write, name: "CLR")
                .WithReservedBits(7, 25);

            Registers.Status.Define(registers)
                .WithFlag(0, FieldMode.Read, valueProviderCallback: _ => TxBusy, name: "TX_BUSY")
                .WithFlag(1, FieldMode.Read, valueProviderCallback: _ => false, name: "RX_BUSY")
                .WithReservedBits(2, 30);

            Registers.Setup.Define(registers)
                .WithFlag(0, out parityEnable, name: "PARITY_ENA")
                .WithValueField(1, 2, out bitLength, name: "BIT_LENGTH")
                .WithFlag(3, out twoStopBits, name: "STOP_BITS")
                .WithFlag(4, out polling, name: "POLLING_EN")
                .WithFlag(5, writeCallback: (_, value) =>
                {
                    if(value)
                    {
                        ClearBuffer();
                    }
                }, name: "CLEAN_FIFO")
                .WithReservedBits(6, 2)
                .WithFlag(8, out txEnable, name: "TX_ENA")
                .WithFlag(9, out rxEnable, name: "RX_ENA")
                .WithReservedBits(10, 6)
                .WithValueField(16, 16, out divider, name: "CLKDIV")
                .WithWriteCallback((_, __) => Receive());

            // Reading the errors clears them
            Registers.Error.Define(registers)
                .WithFlag(0, FieldMode.Read, valueProviderCallback: _ => false, name: "RX_ERR_OVERFLOW")
                .WithFlag(1, FieldMode.Read, valueProviderCallback: _ => false, name: "RX_ERR_PARITY")
                .WithReservedBits(2, 30);

            Registers.InterruptEnable.Define(registers)
                .WithFlag(0, out rxCharInterrupt, name: "RX")
                .WithFlag(1, out errorInterrupt, name: "ERROR")
                .WithReservedBits(2, 30)
                .WithWriteCallback((_, __) => Receive());

            Registers.Valid.Define(registers)
                .WithFlag(0, FieldMode.Read, valueProviderCallback: _ => UsesDataRegister && Count > 0, name: "READY")
                .WithReservedBits(1, 31);

            Registers.Data.Define(registers)
                .WithValueField(0, 8, FieldMode.Read, valueProviderCallback: _ =>
                {
                    if(UsesDataRegister && TryGetCharacter(out var character))
                    {
                        lastData = character;
                    }
                    return lastData;
                }, name: "BYTE")
                .WithReservedBits(8, 24);
        }

        public override void Reset()
        {
            base.Reset();
            registers.Reset();
            rxAddress = 0;
            rxSize = 0;
            rxDone = 0;
            rxActive = false;
            txAddress = 0;
            txSize = 0;
            txGeneration++;
            txEnd = 0;
            lastData = 0;
        }

        public uint ReadDoubleWord(long offset)
        {
            return registers.Read(offset);
        }

        public void WriteDoubleWord(long offset, uint value)
        {
            registers.Write(offset, value);
        }

        public long Size => 0x1000;

        // The receive channel has filled its buffer
        public GPIO RxIRQ { get; }

        // The transmit channel has sent its buffer
        public GPIO TxIRQ { get; }

        // A character has been received, with its interrupt enabled and without polling
        public GPIO RxCharIRQ { get; }

        // An overflow or a parity error, neither of which the model has
        public GPIO ErrorIRQ { get; }

        public override Bits StopBits => twoStopBits.Value ? Bits.Two : Bits.One;

        public override Parity ParityBit => parityEnable.Value ? Parity.Even : Parity.None;

        public override uint BaudRate => (uint)(frequency / ((long)divider.Value + 1));

        protected override void CharWritten()
        {
            if(UsesDataRegister)
            {
                if(rxCharInterrupt.Value && !polling.Value)
                {
                    RxCharIRQ.Blink();
                }
                return;
            }
            Receive();
        }

        protected override void QueueEmptied()
        {
            // Nothing follows from an empty queue
        }

        // Move what has been received to the buffer of the receive channel
        private void Receive()
        {
            if(UsesDataRegister || !rxEnable.Value)
            {
                return;
            }

            while(rxActive && Count > 0)
            {
                if(rxSize == 0)
                {
                    this.Log(LogLevel.Warning, "The receive channel is enabled without a size");
                    rxActive = false;
                    return;
                }
                if(!TryGetCharacter(out var character))
                {
                    return;
                }
                Machine.GetSystemBus(this).WriteByte(rxAddress + rxDone, character);
                rxDone++;
                if(rxDone == rxSize)
                {
                    rxDone = 0;
                    rxActive = rxContinuous.Value;
                    RxIRQ.Blink();
                }
            }
        }

        // Send the buffer of the transmit channel
        private void Transmit()
        {
            if(txSize == 0)
            {
                this.Log(LogLevel.Warning, "The transmit channel is enabled without a size");
                return;
            }
            if(TxBusy)
            {
                this.Log(LogLevel.Warning, "A second buffer for the transmit channel is not queued");
                return;
            }
            if(txContinuous.Value)
            {
                this.Log(LogLevel.Warning, "The continuous mode of the transmit channel is not modelled");
            }

            var data = Machine.GetSystemBus(this).ReadBytes(txAddress, (int)txSize);
            if(txEnable.Value)
            {
                foreach(var character in data)
                {
                    TransmitCharacter(character);
                }
            }
            else
            {
                this.Log(LogLevel.Warning, "{0} bytes are not sent, as the transmitter is disabled", data.Length);
            }

            // A start bit, five to eight data bits, parity and one or two stop bits
            var bits = 1 + 5 + (long)bitLength.Value + (parityEnable.Value ? 1 : 0) + (twoStopBits.Value ? 2 : 1);
            var baudRate = BaudRate;
            var microseconds = baudRate == 0 ? 0 : (ulong)(data.Length * bits * 1000000 / baudRate);
            if(microseconds == 0)
            {
                TxIRQ.Blink();
                return;
            }

            var generation = ++txGeneration;
            txEnd = (ulong)Machine.ElapsedVirtualTime.TimeElapsed.TotalMicroseconds + microseconds;
            Machine.ScheduleAction(TimeInterval.FromMicroseconds(microseconds), _ =>
            {
                if(generation == txGeneration)
                {
                    txEnd = 0;
                    TxIRQ.Blink();
                }
            });
        }

        private bool UsesDataRegister => polling.Value || rxCharInterrupt.Value;

        private bool TxBusy => txEnd != 0 && (ulong)Machine.ElapsedVirtualTime.TimeElapsed.TotalMicroseconds < txEnd;

        private uint rxAddress;
        private uint rxSize;
        private uint rxDone;
        private bool rxActive;
        private uint txAddress;
        private uint txSize;
        private ulong txEnd;
        private int txGeneration;
        private byte lastData;

        private readonly IFlagRegisterField rxContinuous;
        private readonly IFlagRegisterField txContinuous;
        private readonly IFlagRegisterField parityEnable;
        private readonly IFlagRegisterField twoStopBits;
        private readonly IFlagRegisterField polling;
        private readonly IFlagRegisterField txEnable;
        private readonly IFlagRegisterField rxEnable;
        private readonly IFlagRegisterField rxCharInterrupt;
        private readonly IFlagRegisterField errorInterrupt;
        private readonly IValueRegisterField divider;
        private readonly IValueRegisterField bitLength;
        private readonly DoubleWordRegisterCollection registers;
        private readonly long frequency;

        private enum Registers : long
        {
            RxAddress = 0x00,
            RxSize = 0x04,
            RxConfig = 0x08,
            TxAddress = 0x10,
            TxSize = 0x14,
            TxConfig = 0x18,
            Status = 0x20,
            Setup = 0x24,
            Error = 0x28,
            InterruptEnable = 0x2c,
            Valid = 0x30,
            Data = 0x34,
        }
    }
}
