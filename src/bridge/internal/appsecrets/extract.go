// Package appsecrets recovers application-local runtime values from the
// stripped ARM64 libsecrets.so shipped in the VTech Android application.
package appsecrets

import (
	"crypto/sha256"
	"encoding/binary"
	"errors"
	"fmt"
	"os"
	"strings"
)

const (
	elfHeaderSize = 64
	ptLoad        = 1
	ptDynamic     = 2
	dtNull        = 0
	dtHash        = 4
	dtStrtab      = 5
	dtSymtab      = 6
	dtStrsz       = 10
	dtSyment      = 11
	dtGNUHash     = 0x6ffffef5
)

var getterNames = map[string]string{
	"license":       "Java_endEn_EndEn_getTkLK",
	"client_id":     "Java_endEn_EndEn_getTkClientI",
	"client_secret": "Java_endEn_EndEn_getTkClientS",
}

// Values are decoded in memory and must not be logged or committed.
type Values struct {
	LicenseKey   string
	ClientID     string
	ClientSecret string
}

type segment struct {
	offset uint64
	vaddr  uint64
	filesz uint64
}

type image struct {
	raw      []byte
	segments []segment
	symbols  map[string]uint64
}

// ExtractFile decodes the three required getters without executing the library.
func ExtractFile(path string) (Values, error) {
	raw, err := os.ReadFile(path)
	if err != nil {
		return Values{}, fmt.Errorf("read libsecrets.so: %w", err)
	}
	return Extract(raw)
}

// Extract parses a section-header-stripped ELF64/AArch64 shared object through
// its program headers and dynamic table, then decodes the exported JNI getters.
func Extract(raw []byte) (Values, error) {
	img, err := parseELF(raw)
	if err != nil {
		return Values{}, err
	}
	decoded := make(map[string]string, len(getterNames))
	for field, symbol := range getterNames {
		address, ok := img.symbols[symbol]
		if !ok {
			return Values{}, fmt.Errorf("unsupported libsecrets.so: required getter %s is absent", symbol)
		}
		value, err := img.decodeGetter(address)
		if err != nil {
			return Values{}, fmt.Errorf("unsupported libsecrets.so getter %s: %w", symbol, err)
		}
		decoded[field] = value
	}
	return Values{
		LicenseKey:   decoded["license"],
		ClientID:     decoded["client_id"],
		ClientSecret: decoded["client_secret"],
	}, nil
}

func parseELF(raw []byte) (*image, error) {
	if len(raw) < elfHeaderSize || string(raw[:4]) != "\x7fELF" {
		return nil, errors.New("libsecrets.so is not an ELF file")
	}
	if raw[4] != 2 || raw[5] != 1 {
		return nil, errors.New("libsecrets.so must be little-endian ELF64")
	}
	if binary.LittleEndian.Uint16(raw[18:20]) != 183 {
		return nil, errors.New("libsecrets.so must target AArch64")
	}
	phoff := binary.LittleEndian.Uint64(raw[32:40])
	phentsize := uint64(binary.LittleEndian.Uint16(raw[54:56]))
	phnum := uint64(binary.LittleEndian.Uint16(raw[56:58]))
	if phentsize < 56 || phnum == 0 || !rangeOK(raw, phoff, phentsize*phnum) {
		return nil, errors.New("invalid ELF program header table")
	}

	img := &image{raw: raw}
	var dynamic segment
	for index := uint64(0); index < phnum; index++ {
		base := phoff + index*phentsize
		typeValue := binary.LittleEndian.Uint32(raw[base : base+4])
		seg := segment{
			offset: binary.LittleEndian.Uint64(raw[base+8 : base+16]),
			vaddr:  binary.LittleEndian.Uint64(raw[base+16 : base+24]),
			filesz: binary.LittleEndian.Uint64(raw[base+32 : base+40]),
		}
		if !rangeOK(raw, seg.offset, seg.filesz) {
			return nil, errors.New("ELF segment exceeds file bounds")
		}
		switch typeValue {
		case ptLoad:
			img.segments = append(img.segments, seg)
		case ptDynamic:
			dynamic = seg
		}
	}
	if len(img.segments) == 0 || dynamic.filesz == 0 {
		return nil, errors.New("ELF has no load or dynamic segment")
	}

	dynamicValues := make(map[int64]uint64)
	for offset := dynamic.offset; offset+16 <= dynamic.offset+dynamic.filesz; offset += 16 {
		tag := int64(binary.LittleEndian.Uint64(raw[offset : offset+8]))
		value := binary.LittleEndian.Uint64(raw[offset+8 : offset+16])
		if tag == dtNull {
			break
		}
		dynamicValues[tag] = value
	}
	strtabVA, symtabVA := dynamicValues[dtStrtab], dynamicValues[dtSymtab]
	strsz, syment := dynamicValues[dtStrsz], dynamicValues[dtSyment]
	if strtabVA == 0 || symtabVA == 0 || strsz == 0 || syment < 24 {
		return nil, errors.New("ELF dynamic symbol metadata is incomplete")
	}
	strtabOffset, err := img.fileOffset(strtabVA, strsz)
	if err != nil {
		return nil, fmt.Errorf("map dynamic string table: %w", err)
	}
	strtab := raw[strtabOffset : strtabOffset+strsz]

	count, err := img.symbolCount(dynamicValues)
	if err != nil {
		return nil, err
	}
	symtabOffset, err := img.fileOffset(symtabVA, count*syment)
	if err != nil {
		return nil, fmt.Errorf("map dynamic symbol table: %w", err)
	}
	img.symbols = make(map[string]uint64)
	wanted := make(map[string]struct{}, len(getterNames))
	for _, name := range getterNames {
		wanted[name] = struct{}{}
	}
	for index := uint64(0); index < count; index++ {
		base := symtabOffset + index*syment
		nameOffset := uint64(binary.LittleEndian.Uint32(raw[base : base+4]))
		if nameOffset >= uint64(len(strtab)) {
			continue
		}
		name := cString(strtab[nameOffset:])
		if _, ok := wanted[name]; !ok {
			continue
		}
		value := binary.LittleEndian.Uint64(raw[base+8 : base+16])
		if value != 0 {
			img.symbols[name] = value
		}
	}
	return img, nil
}

func (img *image) symbolCount(dynamicValues map[int64]uint64) (uint64, error) {
	if address := dynamicValues[dtHash]; address != 0 {
		offset, err := img.fileOffset(address, 8)
		if err != nil {
			return 0, fmt.Errorf("map ELF hash table: %w", err)
		}
		count := uint64(binary.LittleEndian.Uint32(img.raw[offset+4 : offset+8]))
		if count == 0 || count > 1<<20 {
			return 0, errors.New("invalid ELF hash symbol count")
		}
		return count, nil
	}
	address := dynamicValues[dtGNUHash]
	if address == 0 {
		return 0, errors.New("ELF has no dynamic hash table")
	}
	offset, err := img.fileOffset(address, 16)
	if err != nil {
		return 0, fmt.Errorf("map GNU hash table: %w", err)
	}
	nbuckets := uint64(binary.LittleEndian.Uint32(img.raw[offset : offset+4]))
	symoffset := uint64(binary.LittleEndian.Uint32(img.raw[offset+4 : offset+8]))
	bloomSize := uint64(binary.LittleEndian.Uint32(img.raw[offset+8 : offset+12]))
	if nbuckets == 0 || bloomSize == 0 || nbuckets > 1<<20 || bloomSize > 1<<20 {
		return 0, errors.New("invalid GNU hash header")
	}
	bucketsOffset := offset + 16 + bloomSize*8
	if !rangeOK(img.raw, bucketsOffset, nbuckets*4) {
		return 0, errors.New("GNU hash buckets exceed file bounds")
	}
	maxBucket := uint64(0)
	for index := uint64(0); index < nbuckets; index++ {
		value := uint64(binary.LittleEndian.Uint32(img.raw[bucketsOffset+index*4 : bucketsOffset+index*4+4]))
		if value > maxBucket {
			maxBucket = value
		}
	}
	if maxBucket < symoffset {
		return symoffset, nil
	}
	chainOffset := bucketsOffset + nbuckets*4 + (maxBucket-symoffset)*4
	for symbol := maxBucket; symbol < 1<<20; symbol++ {
		if !rangeOK(img.raw, chainOffset, 4) {
			return 0, errors.New("GNU hash chain exceeds file bounds")
		}
		value := binary.LittleEndian.Uint32(img.raw[chainOffset : chainOffset+4])
		chainOffset += 4
		if value&1 != 0 {
			return symbol + 1, nil
		}
	}
	return 0, errors.New("GNU hash chain is unterminated")
}

func (img *image) decodeGetter(address uint64) (string, error) {
	functionOffset, err := img.fileOffset(address, 4)
	if err != nil {
		return "", fmt.Errorf("map function: %w", err)
	}
	maxBytes := uint64(320)
	if uint64(len(img.raw))-functionOffset < maxBytes {
		maxBytes = uint64(len(img.raw)) - functionOffset
	}

	// Getter implementations may contain unrelated address calculations or
	// comparisons before the blob loop. Collect every plausible pair and accept
	// only a uniquely decodable printable result.
	type addressCandidate struct {
		address  uint64
		position uint64
	}
	type lengthCandidate struct {
		length   uint64
		position uint64
	}
	adrpTargets := make(map[uint32]uint64)
	var addresses []addressCandidate
	var lengths []lengthCandidate
	for cursor := uint64(0); cursor+4 <= maxBytes; cursor += 4 {
		instruction := binary.LittleEndian.Uint32(img.raw[functionOffset+cursor : functionOffset+cursor+4])
		if instruction == 0xd65f03c0 { // ret
			break
		}
		pc := address + cursor
		if instruction&0x9f000000 == 0x90000000 {
			immlo := int64((instruction >> 29) & 3)
			immhi := int64((instruction >> 5) & 0x7ffff)
			immediate := (immhi << 2) | immlo
			if immediate&(1<<20) != 0 {
				immediate -= 1 << 21
			}
			adrpTargets[instruction&31] = uint64(int64(pc&^0xfff) + (immediate << 12))
			continue
		}
		if instruction&0xff000000 == 0x91000000 {
			rd := instruction & 31
			rn := (instruction >> 5) & 31
			if target, ok := adrpTargets[rn]; ok && rd == rn {
				immediate := uint64((instruction >> 10) & 0xfff)
				if instruction&(1<<22) != 0 {
					immediate <<= 12
				}
				addresses = append(addresses, addressCandidate{address: target + immediate, position: cursor})
			}
		}
		if instruction&0x7f00001f == 0x7100001f {
			immediate := uint64((instruction >> 10) & 0xfff)
			if instruction&(1<<22) != 0 {
				immediate <<= 12
			}
			if immediate > 8 && immediate <= 4096 {
				lengths = append(lengths, lengthCandidate{length: immediate, position: cursor})
			}
		}
	}
	if len(addresses) == 0 || len(lengths) == 0 {
		return "", errors.New("ARM64 blob address or length was not recognized")
	}

	digest := fmt.Sprintf("%x", sha256.Sum256([]byte("key")))
	results := make(map[string]struct{})
	for _, candidate := range addresses {
		blobLength := uint64(0)
		for _, length := range lengths {
			if length.position > candidate.position {
				blobLength = length.length
				break
			}
		}
		if blobLength == 0 {
			continue
		}
		blobOffset, mapErr := img.fileOffset(candidate.address, blobLength)
		if mapErr != nil {
			continue
		}
		decoded := make([]byte, blobLength)
		printable := true
		for index := range decoded {
			decoded[index] = img.raw[blobOffset+uint64(index)] ^ digest[index%len(digest)]
			if decoded[index] < 0x20 || decoded[index] > 0x7e {
				printable = false
				break
			}
		}
		if printable {
			results[string(decoded)] = struct{}{}
		}
	}
	if len(results) != 1 {
		return "", fmt.Errorf("ARM64 getter produced %d plausible decoded values", len(results))
	}
	for result := range results {
		return result, nil
	}
	panic("unreachable")
}

func (img *image) fileOffset(address, size uint64) (uint64, error) {
	for _, seg := range img.segments {
		if address >= seg.vaddr && address-seg.vaddr <= seg.filesz && size <= seg.filesz-(address-seg.vaddr) {
			return seg.offset + (address - seg.vaddr), nil
		}
	}
	return 0, errors.New("virtual address is outside file-backed load segments")
}

func rangeOK(raw []byte, offset, size uint64) bool {
	return offset <= uint64(len(raw)) && size <= uint64(len(raw))-offset
}

func cString(value []byte) string {
	if index := strings.IndexByte(string(value), 0); index >= 0 {
		return string(value[:index])
	}
	return string(value)
}
