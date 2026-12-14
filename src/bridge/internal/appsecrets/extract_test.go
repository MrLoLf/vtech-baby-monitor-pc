package appsecrets

import (
	"crypto/sha256"
	"encoding/binary"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
)

func TestExtractSyntheticSectionlessELF(t *testing.T) {
	expected := Values{
		LicenseKey:   "fixture-license-value",
		ClientID:     "fixture-client-id",
		ClientSecret: "fixture-client-secret-value",
	}
	raw := syntheticELF(t, expected)
	actual, err := Extract(raw)
	if err != nil {
		t.Fatal(err)
	}
	if actual != expected {
		t.Fatal("decoded values did not match synthetic inputs")
	}
}

func TestExtractIgnoresUnrelatedInstructionsBeforeGetter(t *testing.T) {
	expected := Values{
		LicenseKey: "fixture-license-value", ClientID: "fixture-client-id", ClientSecret: "fixture-client-secret-value",
	}
	raw := syntheticELF(t, expected)
	// Move the real license getter past an unrelated ADRP/ADD/CMP sequence.
	copy(raw[0x100c:0x101c], raw[0x1000:0x1010])
	writeAddressAndLength(raw[0x1000:0x100c], 0x1000, 0x2000, 12)
	for index := 0; index < 12; index++ {
		raw[0x2000+index] = 0xff
	}
	actual, err := Extract(raw)
	if err != nil {
		t.Fatal(err)
	}
	if actual != expected {
		t.Fatal("decoded values changed after unrelated instructions")
	}
}

func TestExtractRejectsInvalidAndUnsupportedELF(t *testing.T) {
	if _, err := Extract([]byte("not an ELF")); err == nil {
		t.Fatal("invalid ELF was accepted")
	}
	raw := syntheticELF(t, Values{
		LicenseKey: "fixture-license-value", ClientID: "fixture-client-id", ClientSecret: "fixture-client-secret-value",
	})
	// Remove one getter name from the dynamic string table without placing a
	// secret in the diagnostic.
	needle := []byte(getterNames["client_secret"])
	index := strings.Index(string(raw), string(needle))
	if index < 0 {
		t.Fatal("synthetic symbol not found")
	}
	raw[index] = 'X'
	if _, err := Extract(raw); err == nil || !strings.Contains(err.Error(), "required getter") {
		t.Fatalf("unsupported ELF error = %v", err)
	}
}

func TestWritePrivateFilesUsesOwnerOnlyMode(t *testing.T) {
	values := Values{
		LicenseKey: "fixture-license-value", ClientID: "fixture-client-id", ClientSecret: "fixture-client-secret-value",
	}
	dir := t.TempDir()
	licensePath := filepath.Join(dir, "private", "license")
	cloudPath := filepath.Join(dir, "private", "cloud.env")
	if err := WritePrivateFiles(values, licensePath, cloudPath); err != nil {
		t.Fatal(err)
	}
	for _, path := range []string{licensePath, cloudPath} {
		info, err := os.Stat(path)
		if err != nil {
			t.Fatal(err)
		}
		if info.Mode().Perm() != 0o600 {
			t.Fatalf("%s mode = %o", filepath.Base(path), info.Mode().Perm())
		}
	}
	cloud, err := os.ReadFile(cloudPath)
	if err != nil {
		t.Fatal(err)
	}
	if !strings.Contains(string(cloud), "VTECH_CLOUD_CLIENT_ID=") || !strings.Contains(string(cloud), "VTECH_CLOUD_CLIENT_SECRET=") {
		t.Fatal("generated cloud environment is missing variable names")
	}
}

func TestWritePrivateFilesRejectsUnignoredRepositoryPath(t *testing.T) {
	dir := t.TempDir()
	if output, err := exec.Command("git", "init", "--quiet", dir).CombinedOutput(); err != nil {
		t.Fatalf("git init: %v: %s", err, output)
	}
	values := Values{
		LicenseKey: "fixture-license-value", ClientID: "fixture-client-id", ClientSecret: "fixture-client-secret-value",
	}
	err := WritePrivateFiles(values, filepath.Join(dir, "license.txt"), filepath.Join(dir, "cloud.env"))
	if err == nil || !strings.Contains(err.Error(), "not gitignored") {
		t.Fatalf("expected unignored output rejection, got %v", err)
	}
	if err := os.WriteFile(filepath.Join(dir, ".gitignore"), []byte("private/\n"), 0o600); err != nil {
		t.Fatal(err)
	}
	if err := WritePrivateFiles(values, filepath.Join(dir, "private", "license.txt"), filepath.Join(dir, "private", "cloud.env")); err != nil {
		t.Fatalf("ignored private output rejected: %v", err)
	}
}

func TestErrorsDoNotContainRecoveredValues(t *testing.T) {
	values := Values{
		LicenseKey: "fixture-license-value", ClientID: "fixture-client-id", ClientSecret: "fixture-client-secret-value",
	}
	err := WritePrivateFiles(values, "", "")
	if err == nil {
		t.Fatal("expected output error")
	}
	for _, secret := range []string{values.LicenseKey, values.ClientID, values.ClientSecret} {
		if strings.Contains(err.Error(), secret) {
			t.Fatal("error contains a recovered value")
		}
	}
}

func syntheticELF(t *testing.T, values Values) []byte {
	t.Helper()
	const size = 0x3000
	raw := make([]byte, size)
	copy(raw[:4], "\x7fELF")
	raw[4], raw[5] = 2, 1
	binary.LittleEndian.PutUint16(raw[16:18], 3)
	binary.LittleEndian.PutUint16(raw[18:20], 183)
	binary.LittleEndian.PutUint32(raw[20:24], 1)
	binary.LittleEndian.PutUint64(raw[32:40], 0x40)
	binary.LittleEndian.PutUint16(raw[52:54], 64)
	binary.LittleEndian.PutUint16(raw[54:56], 56)
	binary.LittleEndian.PutUint16(raw[56:58], 2)

	putProgramHeader(raw[0x40:], ptLoad, 0, 0, size)
	putProgramHeader(raw[0x40+56:], ptDynamic, 0x200, 0x200, 0x100)

	stringsTable := []byte{0}
	names := []string{
		getterNames["license"], getterNames["client_id"], getterNames["client_secret"],
	}
	nameOffsets := make([]uint32, len(names))
	for index, name := range names {
		nameOffsets[index] = uint32(len(stringsTable))
		stringsTable = append(stringsTable, name...)
		stringsTable = append(stringsTable, 0)
	}
	copy(raw[0x400:], stringsTable)

	putDynamic(raw[0x200:], dtStrtab, 0x400)
	putDynamic(raw[0x210:], dtStrsz, uint64(len(stringsTable)))
	putDynamic(raw[0x220:], dtSymtab, 0x600)
	putDynamic(raw[0x230:], dtSyment, 24)
	putDynamic(raw[0x240:], dtHash, 0x500)
	putDynamic(raw[0x250:], dtNull, 0)
	binary.LittleEndian.PutUint32(raw[0x500:0x504], 1)
	binary.LittleEndian.PutUint32(raw[0x504:0x508], 4)

	functionAddresses := []uint64{0x1000, 0x1100, 0x1200}
	blobAddresses := []uint64{0x2100, 0x2200, 0x2300}
	plain := []string{values.LicenseKey, values.ClientID, values.ClientSecret}
	for index := range names {
		symbol := 0x600 + (index+1)*24
		binary.LittleEndian.PutUint32(raw[symbol:symbol+4], nameOffsets[index])
		raw[symbol+4] = 0x12
		binary.LittleEndian.PutUint64(raw[symbol+8:symbol+16], functionAddresses[index])
		writeGetter(t, raw, functionAddresses[index], blobAddresses[index], plain[index])
	}
	return raw
}

func putProgramHeader(dst []byte, kind uint32, offset, address, size uint64) {
	binary.LittleEndian.PutUint32(dst[:4], kind)
	binary.LittleEndian.PutUint32(dst[4:8], 5)
	binary.LittleEndian.PutUint64(dst[8:16], offset)
	binary.LittleEndian.PutUint64(dst[16:24], address)
	binary.LittleEndian.PutUint64(dst[32:40], size)
	binary.LittleEndian.PutUint64(dst[40:48], size)
	binary.LittleEndian.PutUint64(dst[48:56], 0x1000)
}

func putDynamic(dst []byte, tag int64, value uint64) {
	binary.LittleEndian.PutUint64(dst[:8], uint64(tag))
	binary.LittleEndian.PutUint64(dst[8:16], value)
}

func writeGetter(t *testing.T, raw []byte, functionAddress, blobAddress uint64, plain string) {
	t.Helper()
	writeAddressAndLength(raw[functionAddress:functionAddress+12], functionAddress, blobAddress, len(plain))
	binary.LittleEndian.PutUint32(raw[functionAddress+12:functionAddress+16], 0xd65f03c0)
	digest := fmt.Sprintf("%x", sha256.Sum256([]byte("key")))
	for index := range plain {
		raw[int(blobAddress)+index] = plain[index] ^ digest[index%len(digest)]
	}
}

func writeAddressAndLength(dst []byte, functionAddress, blobAddress uint64, length int) {
	pageDelta := (int64(blobAddress&^0xfff) - int64(functionAddress&^0xfff)) >> 12
	immediate := uint64(pageDelta) & ((1 << 21) - 1)
	adrp := uint32(0x90000008) | uint32(immediate&3)<<29 | uint32(immediate>>2)<<5
	add := uint32(0x91000108) | uint32(blobAddress&0xfff)<<10
	cmp := uint32(0x7100001f) | uint32(length)<<10 | 9<<5
	binary.LittleEndian.PutUint32(dst[0:4], adrp)
	binary.LittleEndian.PutUint32(dst[4:8], add)
	binary.LittleEndian.PutUint32(dst[8:12], cmp)
}
