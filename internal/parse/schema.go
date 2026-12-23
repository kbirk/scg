package parse

import (
	"fmt"
	"strings"

	"github.com/kbirk/scg/internal/util"
)

// schemaHasher computes fingerprints of the types a method exchanges. The wire
// format carries neither field numbers nor types, so two peers understand each
// other only if they agree on both; comparing fingerprints detects that they
// don't. A fingerprint covers the fields of a message in wire order with their
// names and types, following nested types into other messages, enums and
// typedefs. It does not cover what is never on the wire: the names of messages,
// typedefs and enums, constants, comments and the order of definitions.
//
// Must only be used once message references are known to be acyclic.
type schemaHasher struct {
	parse *Parse
	memo  map[string]string // canonical form of each message, by qualified name
}

func newSchemaHasher(parse *Parse) *schemaHasher {
	return &schemaHasher{parse: parse, memo: map[string]string{}}
}

// method returns the fingerprint of a method: its request and response types and
// whether each is streamed. It is never 0, which means "unknown" on the wire.
func (h *schemaHasher) method(method *ServiceMethodDefinition) uint64 {
	side := func(dataType *DataTypeDefinition, stream bool) string {
		if stream {
			return "stream " + h.dataType(dataType)
		}
		return h.dataType(dataType)
	}
	sum := util.HashStringToUInt64(side(method.Argument, method.ArgumentStream) + " returns " + side(method.Return, method.ReturnStream))
	if sum == 0 {
		return 1
	}
	return sum
}

func (h *schemaHasher) dataType(dataType *DataTypeDefinition) string {
	switch dataType.Type {
	case DataTypeList:
		return "list<" + h.dataType(dataType.SubType) + ">"
	case DataTypeMap:
		return "map<" + h.comparable(dataType.Key) + "," + h.dataType(dataType.SubType) + ">"
	case DataTypeCustom:
		return h.custom(dataType.CustomTypePackage, dataType.CustomType)
	default:
		return dataType.ToString()
	}
}

func (h *schemaHasher) comparable(dataType *DataTypeComparableDefinition) string {
	if dataType.Type == DataTypeComparableCustom {
		return h.custom(dataType.CustomTypePackage, dataType.CustomType)
	}
	return dataType.ToString()
}

func (h *schemaHasher) custom(pkgName string, name string) string {
	pkg := h.parse.Packages[pkgName]
	if msg, ok := pkg.MessageDefinitions[name]; ok {
		return h.message(msg)
	}
	if typedef, ok := pkg.Typedefs[name]; ok {
		return h.comparable(typedef.DataTypeDefinition)
	}
	values := pkg.Enums[name].ValuesByIndex()
	names := make([]string, len(values))
	for i, value := range values {
		names[i] = value.Name
	}
	return "enum{" + strings.Join(names, ",") + "}"
}

// message returns a message's fingerprint rather than its full description, which
// would grow exponentially where messages share the messages they contain.
func (h *schemaHasher) message(msg *MessageDefinition) string {
	key := messageKey(msg.File.Package.Name, msg.Name)
	if res, ok := h.memo[key]; ok {
		return res
	}
	var sb strings.Builder
	for _, field := range msg.FieldsByIndex() {
		sb.WriteString(field.Name + " " + h.dataType(field.DataTypeDefinition) + ";")
	}
	res := fmt.Sprintf("message{%016x}", util.HashStringToUInt64(sb.String()))
	h.memo[key] = res
	return res
}
