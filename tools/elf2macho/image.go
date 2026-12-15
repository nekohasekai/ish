package main

import (
	"cmp"
	"debug/elf"
	"encoding/binary"
	"io"
	"slices"
	"strconv"
	"strings"
)

const (
	Align      = 0x4000
	hostPrefix = "ish_host_"
)

type Region struct {
	Start uint64
	End   uint64
}

func (r Region) Contains(address uint64, size uint64) bool {
	return address >= r.Start && address <= r.End && size <= r.End-address
}

type Image struct {
	Text        Region
	Data        Region
	BSS         Region
	Align       uint64
	Content     []byte
	Symbols     []elf.Symbol
	relocations []relocation
}

type relocation struct {
	address uint64
	kind    elf.R_AARCH64
	symbol  elf.Symbol
	addend  int64
}

func Load(reader io.ReaderAt) (*Image, error) {
	file, err := elf.NewFile(reader)
	if err != nil {
		return nil, err
	}
	defer file.Close()
	if file.Class != elf.ELFCLASS64 || file.Data != elf.ELFDATA2LSB || file.Machine != elf.EM_AARCH64 || file.Type == elf.ET_REL {
		return nil, newError("not a linked little-endian AArch64 ELF: ", file.Machine, " ", file.Type)
	}
	result := &Image{Align: Align}
	err = result.loadSections(file)
	if err != nil {
		return nil, err
	}
	result.Symbols, err = file.Symbols()
	if err != nil {
		return nil, err
	}
	err = result.loadRelocations(file)
	if err != nil {
		return nil, err
	}
	return result, nil
}

func (i *Image) loadSections(file *elf.File) error {
	var sections []*elf.Section
	for _, section := range file.Sections {
		if section.Flags&elf.SHF_ALLOC != 0 && section.Size > 0 {
			sections = append(sections, section)
		}
	}
	slices.SortStableFunc(sections, func(left *elf.Section, right *elf.Section) int {
		return cmp.Compare(left.Addr, right.Addr)
	})
	regions := []*Region{&i.Text, &i.Data, &i.BSS}
	current := -1
	var previousEnd uint64
	for _, section := range sections {
		index := 1
		if section.Flags&elf.SHF_EXECINSTR != 0 {
			index = 0
		} else if section.Type == elf.SHT_NOBITS {
			index = 2
		}
		if section.Addr < previousEnd {
			return newError("section ", section.Name, " overlaps the preceding section")
		}
		previousEnd = section.Addr + section.Size
		if index < current || index > current+1 {
			return newError("section ", section.Name, " breaks the executable, data, NOBITS order")
		}
		if index != current {
			regions[index].Start = section.Addr
			current = index
		}
		regions[index].End = previousEnd
		i.Align = max(i.Align, section.Addralign)
	}
	if current != 2 {
		return newError("missing executable, data or NOBITS sections")
	}
	if i.Align&(i.Align-1) != 0 || i.Align > 0x8000 {
		return newError("unsupported section alignment: ", Hexadecimal(i.Align))
	}
	for _, start := range []uint64{i.Text.Start, i.Data.Start, i.BSS.Start} {
		if start%i.Align != 0 {
			return newError("image region at ", Hexadecimal(start), " is not aligned to ", Hexadecimal(i.Align))
		}
	}
	if i.Data.Start == i.Text.End {
		return newError("the end of the executable sections is indistinguishable from the start of the data sections")
	}
	if i.BSS.Start-i.Data.End >= i.Align {
		return newError("NOBITS sections must directly follow the data sections")
	}
	i.Data.End = i.BSS.Start
	i.BSS.End = (i.BSS.End + Align - 1) &^ (Align - 1)
	i.Content = make([]byte, i.Data.End-i.Text.Start)
	for _, section := range sections {
		if section.Type == elf.SHT_NOBITS {
			continue
		}
		offset := section.Addr - i.Text.Start
		_, err := section.ReadAt(i.Content[offset:offset+section.Size], 0)
		if err != nil {
			return cause(err, "read section ", section.Name)
		}
	}
	return nil
}

func (i *Image) loadRelocations(file *elf.File) error {
	found := false
	for _, section := range file.Sections {
		if section.Type == elf.SHT_REL {
			return newError("unsupported relocation section: ", section.Name)
		}
		if section.Type != elf.SHT_RELA || section.Flags&elf.SHF_ALLOC != 0 {
			continue
		}
		if int(section.Info) >= len(file.Sections) || file.Sections[section.Info].Flags&elf.SHF_ALLOC == 0 {
			continue
		}
		found = true
		data, err := section.Data()
		if err != nil {
			return cause(err, "read section ", section.Name)
		}
		for ; len(data) >= 24; data = data[24:] {
			info := binary.LittleEndian.Uint64(data[8:])
			entry := relocation{
				address: binary.LittleEndian.Uint64(data),
				kind:    elf.R_AARCH64(elf.R_TYPE64(info)),
				addend:  int64(binary.LittleEndian.Uint64(data[16:])),
			}
			if entry.kind == elf.R_AARCH64_NONE || entry.kind == elf.R_AARCH64_NULL {
				continue
			}
			index := elf.R_SYM64(info)
			if index == 0 || int(index) > len(i.Symbols) {
				return newError("relocation at ", Hexadecimal(entry.address), " has no symbol")
			}
			entry.symbol = i.Symbols[index-1]
			if entry.symbol.Name == "" && elf.ST_TYPE(entry.symbol.Info) == elf.STT_SECTION && int(entry.symbol.Section) < len(file.Sections) {
				entry.symbol.Name = file.Sections[entry.symbol.Section].Name
			}
			i.relocations = append(i.relocations, entry)
		}
	}
	if !found {
		return newError("no relocations, link with --emit-relocs")
	}
	slices.SortStableFunc(i.relocations, func(left relocation, right relocation) int {
		return cmp.Compare(left.address, right.address)
	})
	return nil
}

func (i *Image) Region(address uint64) *Region {
	switch {
	case address >= i.BSS.Start:
		return &i.BSS
	case address >= i.Data.Start:
		return &i.Data
	default:
		return &i.Text
	}
}

func (i *Image) symbolRegion(symbol elf.Symbol) (*Region, error) {
	inImage := symbol.Value >= i.Text.Start && symbol.Value <= i.BSS.End
	if symbol.Section == elf.SHN_ABS {
		if inImage {
			return nil, newError("absolute symbol ", symbol.Name, " lies inside the image, define it inside a section")
		}
		return nil, nil
	}
	if !inImage {
		return nil, newError("symbol ", symbol.Name, " is outside the image")
	}
	return i.Region(symbol.Value), nil
}

func isHost(symbol elf.Symbol) bool {
	return symbol.Section == elf.SHN_UNDEF && strings.HasPrefix(symbol.Name, hostPrefix)
}

func Hexadecimal(value uint64) string {
	return "0x" + strconv.FormatUint(value, 16)
}
