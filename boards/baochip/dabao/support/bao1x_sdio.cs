//
// Copyright (c) 2026 Baochip contributors
// SPDX-License-Identifier: Apache-2.0
//

using System;
using System.Numerics;
using Antmicro.Renode.Core;
using Antmicro.Renode.Core.Structure;
using Antmicro.Renode.Core.Structure.Registers;
using Antmicro.Renode.Logging;
using Antmicro.Renode.Peripherals.Bus;
using Antmicro.Renode.Time;

namespace Antmicro.Renode.Peripherals.SD
{
    // The SD host of the uDMA of the bao1x, and the two channels of the uDMA that move its
    // data to and from memory.
    //
    // A write of START sends the command. If the card answers, or no response is asked for,
    // the command ends with the EOT event. If the command reads, the host receives blocks
    // from the end of the command on, also when the card did not answer; if it writes, it
    // sends blocks once the card has answered. A card that does not answer, and data that
    // does not come before the timeout, set bits of the status, and the ERR event comes when
    // the status goes from zero to something else.
    //
    // A command and its data take the time that their bits take on the SD clock. The card
    // gives and takes its data at once: the busy time of a card is not modelled, nor are the
    // CRCs, which the host does not check either. The CMD12 that the host can send by itself
    // (bits 17:16 of CMD_OP) is not modelled.
    public class Bao1xSdio : NullRegistrationPointPeripheralContainer<SDCard>, IDoubleWordPeripheral,
        IProvidesRegisterCollection<DoubleWordRegisterCollection>, IKnownSize
    {
        public Bao1xSdio(IMachine machine, long frequency) : base(machine)
        {
            this.frequency = frequency;
            timeSource = machine;
            sysbus = machine.GetSystemBus(this);
            RxIRQ = new GPIO();
            TxIRQ = new GPIO();
            EotIRQ = new GPIO();
            ErrIRQ = new GPIO();
            rx = new Channel(this, RxIRQ);
            tx = new Channel(this, TxIRQ);
            RegistersCollection = new DoubleWordRegisterCollection(this);
            DefineRegisters();
            Reset();
        }

        public override void Reset()
        {
            RegistersCollection.Reset();
            rx.Reset();
            tx.Reset();
            response = BigInteger.Zero;
            commandStatus = 0;
            dataStatus = 0;
            latchedStatus = 0;
            endOfTransfer = false;
            error = false;
            errorLevel = false;
            commandBusy = false;
            dataState = DataState.Idle;
            // Until a divider is written, the SD clock is the clock of the peripheral
            divider = 0;
            dataTimeout = DefaultDataTimeout;
            generation++;
        }

        public uint ReadDoubleWord(long offset)
        {
            return RegistersCollection.Read(offset);
        }

        public void WriteDoubleWord(long offset, uint value)
        {
            RegistersCollection.Write(offset, value);
        }

        // The SD card of Renode 1.16.1 keeps sending after the single block that a CMD17
        // asked for, where a card returns to the transfer state by itself. With this set,
        // the model tells the card to stop after a single block, which the host does not do.
        public bool StopCardAfterSingleBlock { get; set; }

        public GPIO RxIRQ { get; }

        public GPIO TxIRQ { get; }

        public GPIO EotIRQ { get; }

        public GPIO ErrIRQ { get; }

        public DoubleWordRegisterCollection RegistersCollection { get; }

        public long Size => 0x1000;

        private void DefineRegisters()
        {
            DefineChannel(Registers.RxAddress, rx, "RX");
            DefineChannel(Registers.TxAddress, tx, "TX");

            Registers.Command.Define(this)
                .WithValueField(0, 3, out responseType, FieldMode.Write, name: "CMD_RSP_TYPE")
                .WithReservedBits(3, 5)
                .WithValueField(8, 6, out commandIndex, FieldMode.Write, name: "CMD_OP")
                .WithReservedBits(14, 2)
                .WithValueField(16, 2, out stopOption, FieldMode.Write, name: "CMD_STOPOPT")
                .WithReservedBits(18, 14);

            Registers.Argument.Define(this)
                .WithValueField(0, 32, out commandArgument, FieldMode.Write, name: "CMD_ARG");

            Registers.DataSetup.Define(this)
                .WithFlag(0, out dataEnabled, FieldMode.Write, name: "DATA_EN")
                .WithFlag(1, out dataRead, FieldMode.Write, name: "DATA_RWN")
                .WithFlag(2, out dataQuad, FieldMode.Write, name: "DATA_QUAD")
                .WithReservedBits(3, 5)
                .WithValueField(8, 8, out blockCount, FieldMode.Write, name: "BLOCK_NUM")
                .WithValueField(16, 10, out blockSize, FieldMode.Write, name: "BLOCK_SIZE")
                .WithReservedBits(26, 6);

            Registers.Start.Define(this)
                .WithFlag(0, FieldMode.Write, name: "START", writeCallback: (_, value) =>
                {
                    if(value)
                    {
                        StartCommand();
                    }
                })
                .WithReservedBits(1, 31);

            Registers.Response0.DefineMany(this, 4, (register, index) => register
                .WithValueField(0, 32, FieldMode.Read, name: "RSP",
                    valueProviderCallback: _ => (uint)((response >> (32 * index)) & uint.MaxValue)));

            Registers.ClockDivider.Define(this)
                .WithValueField(0, 8, name: "CLK_DIV", valueProviderCallback: _ => divider,
                    writeCallback: (_, value) => writtenDivider = (uint)value)
                // The divider takes the value, and clears the flag, within a few clocks
                .WithFlag(8, name: "CLK_DIV_VALID", valueProviderCallback: _ => false,
                    writeCallback: (_, value) =>
                    {
                        if(value)
                        {
                            divider = writtenDivider;
                        }
                    })
                .WithReservedBits(9, 23);

            Registers.Status.Define(this)
                .WithFlag(0, name: "EOT", valueProviderCallback: _ => endOfTransfer,
                    writeCallback: (_, value) => endOfTransfer &= !value)
                .WithFlag(1, name: "ERROR", valueProviderCallback: _ => error,
                    writeCallback: (_, value) => error &= !value)
                .WithReservedBits(2, 14)
                .WithValueField(16, 16, FieldMode.Read, name: "STATUS",
                    valueProviderCallback: _ => latchedStatus);

            Registers.DataTimeout.Define(this)
                .WithValueField(0, 20, name: "DATA_TIMEOUT", valueProviderCallback: _ => dataTimeout,
                    writeCallback: (_, value) => dataTimeout = (uint)value)
                .WithValueField(20, 6, FieldMode.Read, name: "DATA_STATE",
                    valueProviderCallback: _ => (ulong)dataState)
                .WithValueField(26, 6, FieldMode.Read, name: "CMD_STATE",
                    valueProviderCallback: _ => commandBusy ? CommandStateBusy : 0);
        }

        private void DefineChannel(Registers first, Channel channel, string name)
        {
            RegistersCollection.DefineRegister((long)first)
                .WithValueField(0, 32, name: name + "_SADDR",
                    valueProviderCallback: _ => channel.CurrentAddress,
                    writeCallback: (_, value) => channel.StartAddress = (uint)value);

            RegistersCollection.DefineRegister((long)first + 4)
                .WithValueField(0, 20, name: name + "_SIZE",
                    valueProviderCallback: _ => channel.BytesLeft,
                    writeCallback: (_, value) => channel.Size = (uint)value)
                .WithReservedBits(20, 12);

            RegistersCollection.DefineRegister((long)first + 8)
                .WithFlag(0, name: "CONTINUOUS", valueProviderCallback: _ => channel.Continuous,
                    writeCallback: (_, value) => channel.Continuous = value)
                .WithReservedBits(1, 3)
                .WithFlag(4, name: "EN", valueProviderCallback: _ => channel.Enabled)
                .WithFlag(5, FieldMode.Read, name: "PENDING", valueProviderCallback: _ => channel.Pending)
                .WithFlag(6, FieldMode.Write, name: "CLR")
                .WithReservedBits(7, 25)
                .WithWriteCallback((_, value) =>
                {
                    if((value & ChannelClear) != 0)
                    {
                        channel.Reset();
                    }
                    else if((value & ChannelEnable) != 0)
                    {
                        channel.Start();
                    }
                });
        }

        // The SD clock in Hz: a divider of zero passes the clock of the peripheral on
        private ulong Clock => divider == 0 ? (ulong)frequency : (ulong)frequency / (2 * divider);

        private TimeInterval Cycles(ulong cycles)
        {
            return TimeInterval.FromNanoseconds(Math.Max(1, cycles * 1000000000 / Clock));
        }

        private void Schedule(ulong cycles, Action action)
        {
            var mine = generation;
            timeSource.ScheduleAction(Cycles(cycles), _ =>
            {
                if(mine == generation)
                {
                    action();
                }
            });
        }

        private void StartCommand()
        {
            if(commandBusy)
            {
                this.Log(LogLevel.Warning, "START while a command is sent: ignored");
                return;
            }
            if(stopOption.Value != 0)
            {
                this.Log(LogLevel.Warning, "The automatic CMD12 (CMD_STOPOPT = {0}) is not modelled", stopOption.Value);
            }

            var index = (uint)commandIndex.Value;
            var type = (ResponseType)responseType.Value;
            var withData = dataEnabled.Value;
            var read = dataRead.Value;

            commandBusy = true;
            commandStatus = 0;
            UpdateError();

            // Start bit, direction, index, argument, CRC and end bit
            Schedule(CommandBits, () =>
            {
                if(withData && read)
                {
                    StartData(true);
                }

                var answered = SendCommand(index, type, out var bits);
                if(type == ResponseType.None)
                {
                    Schedule(IdleBits, () => EndCommand(false, false));
                }
                else if(!answered)
                {
                    Schedule(ResponseTimeoutBits, () => EndCommand(true, false));
                }
                else
                {
                    Schedule(bits + IdleBits, () => EndCommand(false, withData && !read));
                }
            });
        }

        private bool SendCommand(uint index, ResponseType type, out ulong bits)
        {
            bits = 0;
            var card = RegisteredPeripheral;
            if(card == null)
            {
                return false;
            }

            var result = card.HandleCommand(index, (uint)commandArgument.Value);
            switch(type)
            {
            case ResponseType.None:
                return true;
            case ResponseType.Bits48:
            case ResponseType.Bits48NoCrc:
            case ResponseType.Bits48Busy:
                if(result.Length != 32)
                {
                    this.Log(LogLevel.Debug, "CMD{0}: {1} bits from the card for a response of 48 bits", index, result.Length);
                    return false;
                }
                // The host shifts in the six bits after the direction and the 32 bits after them
                bits = 48;
                ShiftResponse(type == ResponseType.Bits48NoCrc ? ReservedIndex : index, 6);
                ShiftResponse(result.AsUInt32(), 32);
                return true;
            case ResponseType.Bits136:
                if(result.Length != 128)
                {
                    this.Log(LogLevel.Debug, "CMD{0}: {1} bits from the card for a response of 136 bits", index, result.Length);
                    return false;
                }
                // The 128 bits after the six reserved ones end with the CRC and the end bit
                bits = 136;
                ShiftResponse(ReservedIndex, 6);
                for(var i = 3; i >= 0; i--)
                {
                    ShiftResponse(result.AsUInt32((uint)(32 * i)), 32);
                }
                return true;
            default:
                this.Log(LogLevel.Warning, "CMD{0}: response type {1} asks for no response", index, type);
                return true;
            }
        }

        private void ShiftResponse(uint value, int count)
        {
            response = ((response << count) | value) & ResponseMask;
        }

        private void EndCommand(bool timedOut, bool startWrite)
        {
            commandBusy = false;
            if(timedOut)
            {
                // There is no end of transfer after a response that did not come
                commandStatus |= StatusTimeout;
                UpdateError();
                return;
            }

            if(startWrite)
            {
                StartData(false);
            }
            latchedStatus = Status;
            endOfTransfer = true;
            EotIRQ.Blink();
        }

        private void StartData(bool read)
        {
            if(dataState != DataState.Idle)
            {
                this.Log(LogLevel.Warning, "Data asked for while data moves: ignored");
                return;
            }

            var bytesPerBlock = (uint)blockSize.Value + 1;
            var blocks = (uint)blockCount.Value + 1;
            var quad = dataQuad.Value;
            // Start bit, data, CRC and end bit of a block, and the gap to the next
            var blockBits = (ulong)(bytesPerBlock * (quad ? 2 : 8) + 18 + 8);
            var card = RegisteredPeripheral;

            dataStatus = 0;
            UpdateError();

            if(bytesPerBlock % 4 != 0)
            {
                this.Log(LogLevel.Warning, "Blocks of {0} bytes: the host moves words", bytesPerBlock);
            }

            if(read)
            {
                dataState = DataState.Receive;
                if(card == null)
                {
                    Schedule(dataTimeout, () => EndData(true));
                    return;
                }
                ReadBlocks(card, bytesPerBlock, blocks, blockBits);
            }
            else
            {
                dataState = DataState.Send;
                WriteBlocks(card, bytesPerBlock, blocks, blockBits);
            }
        }

        private void ReadBlocks(SDCard card, uint bytesPerBlock, uint blocks, ulong blockBits)
        {
            Schedule(blockBits, () =>
            {
                var block = card.ReadData(bytesPerBlock);
                if(!rx.Put(block))
                {
                    this.Log(LogLevel.Warning, "A block from the card is lost: the RX channel does not run");
                }

                if(blocks > 1)
                {
                    ReadBlocks(card, bytesPerBlock, blocks - 1, blockBits);
                }
                else
                {
                    if(StopCardAfterSingleBlock && blockCount.Value == 0)
                    {
                        card.HandleCommand(StopTransmission, 0);
                    }
                    EndData(false);
                }
            });
        }

        private void WriteBlocks(SDCard card, uint bytesPerBlock, uint blocks, ulong blockBits)
        {
            var block = new byte[bytesPerBlock];
            if(!tx.Get(block))
            {
                this.Log(LogLevel.Warning, "The TX channel has no data for a block: the host sends what its FIFO holds");
            }

            Schedule(blockBits, () =>
            {
                card.WriteData(block);
                if(blocks > 1)
                {
                    WriteBlocks(card, bytesPerBlock, blocks - 1, blockBits);
                }
                else
                {
                    EndData(false);
                }
            });
        }

        private void EndData(bool timedOut)
        {
            dataState = DataState.Idle;
            if(timedOut)
            {
                dataStatus |= StatusTimeout;
                UpdateError();
            }
        }

        private uint Status => (dataStatus << 8) | commandStatus;

        private void UpdateError()
        {
            var level = Status != 0;
            if(level && !errorLevel)
            {
                latchedStatus = Status;
                error = true;
                ErrIRQ.Blink();
            }
            errorLevel = level;
        }

        private IValueRegisterField responseType;
        private IValueRegisterField commandIndex;
        private IValueRegisterField stopOption;
        private IValueRegisterField commandArgument;
        private IFlagRegisterField dataEnabled;
        private IFlagRegisterField dataRead;
        private IFlagRegisterField dataQuad;
        private IValueRegisterField blockCount;
        private IValueRegisterField blockSize;

        private BigInteger response;
        private uint commandStatus;
        private uint dataStatus;
        private uint latchedStatus;
        private bool endOfTransfer;
        private bool error;
        private bool errorLevel;
        private bool commandBusy;
        private DataState dataState;
        private uint divider;
        private uint writtenDivider;
        private uint dataTimeout;
        private ulong generation;

        private readonly Channel rx;
        private readonly Channel tx;
        private readonly long frequency;
        private readonly IMachine timeSource;
        private readonly IBusController sysbus;

        private static readonly BigInteger ResponseMask = (BigInteger.One << 136) - 1;

        private const uint ChannelEnable = 1u << 4;
        private const uint ChannelClear = 1u << 6;
        private const uint StatusTimeout = 1;
        private const uint ReservedIndex = 0x3f;
        private const uint StopTransmission = 12;
        private const uint DefaultDataTimeout = 125000;
        private const ulong CommandStateBusy = 6;
        private const ulong CommandBits = 48;
        private const ulong IdleBits = 8;
        private const ulong ResponseTimeoutBits = 38;

        // A channel of the uDMA: it moves bytes between the host and memory until it has
        // moved as many as it was started for, and then gives its event
        private class Channel
        {
            public Channel(Bao1xSdio parent, GPIO irq)
            {
                this.parent = parent;
                this.irq = irq;
            }

            public void Reset()
            {
                Enabled = false;
                Pending = false;
                CurrentAddress = 0;
                BytesLeft = 0;
            }

            public void Start()
            {
                if(Enabled)
                {
                    // A transfer that is asked for while one runs follows it
                    Pending = true;
                    return;
                }
                Load();
                Enabled = BytesLeft != 0;
            }

            public bool Put(byte[] data)
            {
                return Move(data, true);
            }

            public bool Get(byte[] data)
            {
                return Move(data, false);
            }

            public uint StartAddress { get; set; }

            public uint Size { get; set; }

            public bool Continuous { get; set; }

            public bool Enabled { get; private set; }

            public bool Pending { get; private set; }

            public uint CurrentAddress { get; private set; }

            public uint BytesLeft { get; private set; }

            private bool Move(byte[] data, bool toMemory)
            {
                var offset = 0;
                while(offset < data.Length)
                {
                    if(!Enabled)
                    {
                        return false;
                    }

                    var count = (int)Math.Min(BytesLeft, (uint)(data.Length - offset));
                    if(toMemory)
                    {
                        parent.sysbus.WriteBytes(data, CurrentAddress, offset, count);
                    }
                    else
                    {
                        parent.sysbus.ReadBytes(CurrentAddress, count, data, offset);
                    }
                    offset += count;
                    CurrentAddress += (uint)count;
                    BytesLeft -= (uint)count;

                    if(BytesLeft == 0)
                    {
                        if(Continuous || Pending)
                        {
                            Pending = false;
                            Load();
                        }
                        else
                        {
                            Enabled = false;
                        }
                        irq.Blink();
                    }
                }
                return true;
            }

            private void Load()
            {
                CurrentAddress = StartAddress;
                BytesLeft = Size;
            }

            private readonly Bao1xSdio parent;
            private readonly GPIO irq;
        }

        private enum ResponseType
        {
            None = 0,
            Bits48 = 1,
            Bits48NoCrc = 2,
            Bits136 = 3,
            Bits48Busy = 4,
        }

        // States of the data part of the host, as DATA_TIMEOUT tells them
        private enum DataState
        {
            Idle = 0,
            Send = 4,
            Receive = 11,
        }

        private enum Registers
        {
            RxAddress = 0x00,
            RxSize = 0x04,
            RxConfiguration = 0x08,
            TxAddress = 0x10,
            TxSize = 0x14,
            TxConfiguration = 0x18,
            Command = 0x20,
            Argument = 0x24,
            DataSetup = 0x28,
            Start = 0x2c,
            Response0 = 0x30,
            ClockDivider = 0x40,
            Status = 0x44,
            DataTimeout = 0x48,
        }
    }
}
