package theia

import (
	"encoding/binary"
	"errors"
	"fmt"
	"strings"

	"google.golang.org/protobuf/proto"
	"google.golang.org/protobuf/reflect/protoreflect"

	"github.com/perotheia/theia/go/limits"
)

// The wire frame of platform/runtime/include/TheiaMsgHeader.hh: a packed 24-byte
// little-endian header, then the protobuf payload.
//
//	0 bus_type  1 msg_type  2 proto_len u16  4 timestamp_ns u64
//	12 service_id u16  14 method_id u16  16 correlation_id u32  20 sequence_num u16  22 reserved
const (
	headerSize = 24
	busRPC     = 2

	kindCast  = 0x20
	kindCall  = 0x21
	kindReply = 0x22

	// A C++ node receives connected frames into a 48 KiB buffer and loses the rest.
	maxPayload = 48*1024 - headerSize
	// The group sockets take more (PgClient.hh kMaxPgPayload).
	maxGroupPayload = 65000
	// TIPC's largest message; a receive buffer of this size never truncates.
	maxMessage = 66000
)

// ErrTooBig: the encoded message does not fit the receiver's buffer.
var ErrTooBig = errors.New("message too big for the transport")

type frame struct {
	kind    byte
	service uint16
	corr    uint32
	payload []byte
}

// typeName is the C type name nanopb gives the message: system_services_sm_SmStateMsg.
func typeName(d protoreflect.MessageDescriptor) string {
	return strings.ReplaceAll(string(d.FullName()), ".", "_")
}

// serviceID is RemoteCodec.hh's hash_msg_type_: the low half of djb2 over the name.
func serviceID(name string) uint16 {
	h := uint32(5381)
	for i := 0; i < len(name); i++ {
		h = h*33 + uint32(name[i])
	}
	return uint16(h)
}

func nameOf[T proto.Message]() string {
	var zero T
	return typeName(zero.ProtoReflect().Descriptor())
}

func newOf[T proto.Message]() T {
	var zero T
	return zero.ProtoReflect().New().Interface().(T)
}

func encodeFrame(kind byte, corr uint32, m proto.Message, limit int) ([]byte, error) {
	name := typeName(m.ProtoReflect().Descriptor())
	if err := limits.Check(m); err != nil {
		return nil, fmt.Errorf("%s: %w", name, err)
	}
	b, err := proto.MarshalOptions{}.MarshalAppend(make([]byte, headerSize, 256), m)
	if err != nil {
		return nil, fmt.Errorf("%s: %w", name, err)
	}
	if n := len(b) - headerSize; n > limit {
		return nil, fmt.Errorf("%s: %d bytes, limit %d: %w", name, n, limit, ErrTooBig)
	}
	b[0], b[1] = busRPC, kind
	binary.LittleEndian.PutUint16(b[2:], uint16(len(b)-headerSize))
	binary.LittleEndian.PutUint16(b[12:], serviceID(name))
	binary.LittleEndian.PutUint32(b[16:], corr)
	return b, nil
}

// decodeFrame returns a view into b.
func decodeFrame(b []byte) (frame, error) {
	if len(b) < headerSize {
		return frame{}, fmt.Errorf("short frame: %d bytes", len(b))
	}
	if b[0] != busRPC {
		return frame{}, fmt.Errorf("bus type %d", b[0])
	}
	n := int(binary.LittleEndian.Uint16(b[2:]))
	if headerSize+n > len(b) {
		return frame{}, fmt.Errorf("truncated frame: %d of %d bytes", len(b)-headerSize, n)
	}
	return frame{
		kind:    b[1],
		service: binary.LittleEndian.Uint16(b[12:]),
		corr:    binary.LittleEndian.Uint32(b[16:]),
		payload: b[headerSize : headerSize+n],
	}, nil
}
