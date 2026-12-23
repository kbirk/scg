package parse

import (
	"fmt"
	"regexp"
	"strings"
	"unicode"
)

var (
	serviceRegex       = regexp.MustCompile(`(?s)service\s+([a-zA-Z][a-zA-Z_0-9]*)\s*{(.*?)}`)
	serviceMethodRegex = regexp.MustCompile(`^rpc\s+([a-zA-Z][a-zA-Z_0-9]*)\s*\(\s*(stream\s+)?((?:[a-zA-Z][a-zA-Z_0-9]*)(?:\.[a-zA-Z][a-zA-Z_0-9]*)*)\s*\)\s*returns\s*\(\s*(stream\s+)?((?:[a-zA-Z][a-zA-Z_0-9]*)(?:\.[a-zA-Z][a-zA-Z_0-9]*)*)\s*\)\s*;\s*$`)
)

type ServiceMethodDefinition struct {
	// ID is the wire method ID, assigned after resolution as the FNV-1a hash
	// of the package-qualified "pkg.Service/Method" name.
	ID uint64
	// Schema is the fingerprint of the method's request and response types,
	// assigned after resolution; see schemaHasher.
	Schema         uint64
	Name           string
	Argument       *DataTypeDefinition
	ArgumentStream bool
	Return         *DataTypeDefinition
	ReturnStream   bool
	Token          *Token
}

// IsStreaming reports whether either side of the method is a stream.
func (m *ServiceMethodDefinition) IsStreaming() bool {
	return m.ArgumentStream || m.ReturnStream
}

type ServiceDefinition struct {
	// ID is the wire service ID, assigned after resolution as the FNV-1a hash
	// of the package-qualified "pkg.Service" name.
	ID      uint64
	Name    string
	Methods map[string]*ServiceMethodDefinition
	File    *File
	Token   *Token
}

// MethodsSortedByKey returns the service's methods sorted by name, for
// deterministic output.
func (s *ServiceDefinition) MethodsSortedByKey() []*ServiceMethodDefinition {
	res := make([]*ServiceMethodDefinition, 0, len(s.Methods))
	for _, k := range sortedKeys(s.Methods) {
		res = append(res, s.Methods[k])
	}
	return res
}

func tokenizeServiceMethods(input *Token) ([]*Token, *ParsingError) {
	res := []*Token{}

	startLine := input.LineStart
	startChar := input.LineStartCharacterPosition

	line := input.LineStart
	character := input.LineStartCharacterPosition

	methodContent := ""
	hasFoundNonWhitespace := false

	for _, c := range input.Content {

		if !unicode.IsSpace(c) && !hasFoundNonWhitespace {
			hasFoundNonWhitespace = true
			startLine = line
			startChar = character
		}

		if c == '\n' {
			line++
			character = 0
		} else {
			character++
		}

		if hasFoundNonWhitespace {
			methodContent += string(c)
		}

		if c == ';' {
			res = append(res, &Token{
				Type:                       ServiceMethodTokenType,
				Content:                    methodContent,
				LineStart:                  startLine,
				LineEnd:                    line,
				LineStartCharacterPosition: startChar,
				LineEndCharacterPosition:   character,
			})
			methodContent = ""
			startLine = line
			startChar = character
			hasFoundNonWhitespace = false
		}
	}

	if strings.TrimSpace(methodContent) != "" {
		return nil, &ParsingError{
			Message: "unexpected end of method declaration",
			Token:   input,
		}
	}

	return res, nil
}

func parseMethodDefinition(input *Token) (*ServiceMethodDefinition, *ParsingError) {

	match, perr := FindOneMatch(serviceMethodRegex, input)
	if perr != nil || len(match.Captures) != 5 {
		return nil, &ParsingError{
			Message: "invalid method declaration",
			Token:   input,
		}
	}

	name := match.Captures[0].Content
	argumentStream := strings.TrimSpace(match.Captures[1].Content) == "stream"
	argumentType := match.Captures[2]
	returnStream := strings.TrimSpace(match.Captures[3].Content) == "stream"
	returnType := match.Captures[4]

	argumentDefinition, perr := parseDataTypeDefinition(argumentType)
	if perr != nil {
		return nil, perr
	}
	if argumentDefinition.Type != DataTypeCustom {
		return nil, &ParsingError{
			Message: "invalid method argument type, must be a message type",
			Token:   argumentType,
		}
	}

	returnDefinition, perr := parseDataTypeDefinition(returnType)
	if perr != nil {
		return nil, perr
	}
	if returnDefinition.Type != DataTypeCustom {
		return nil, &ParsingError{
			Message: "invalid method return type, must be a message type",
			Token:   returnType,
		}
	}

	return &ServiceMethodDefinition{
		Name:           name,
		Argument:       argumentDefinition,
		ArgumentStream: argumentStream,
		Return:         returnDefinition,
		ReturnStream:   returnStream,
		Token:          input,
	}, nil
}

func parseServiceDefinitions(tokens []*Token) (map[string]*ServiceDefinition, *ParsingError) {

	services := map[string]*ServiceDefinition{}

	for _, token := range tokens {
		if token.Type != ServiceTokenType {
			continue
		}

		match, perr := FindOneMatch(serviceRegex, token)
		if perr != nil || len(match.Captures) != 2 {
			return nil, &ParsingError{
				Message: "invalid service definition",
				Token:   token,
			}
		}

		service := &ServiceDefinition{
			Name:    match.Captures[0].Content,
			Methods: map[string]*ServiceMethodDefinition{},
			Token:   token,
		}

		methods, perr := tokenizeServiceMethods(match.Captures[1])
		if perr != nil {
			return nil, perr
		}

		for _, method := range methods {
			methodDefinition, perr := parseMethodDefinition(method)
			if perr != nil {
				return nil, perr
			}
			_, ok := service.Methods[methodDefinition.Name]
			if ok {
				return nil, &ParsingError{
					Message: fmt.Sprintf("duplicate method name %s", methodDefinition.Name),
					Token:   methodDefinition.Token,
				}
			}
			service.Methods[methodDefinition.Name] = methodDefinition
		}

		_, ok := services[service.Name]
		if ok {
			return nil, &ParsingError{
				Message: fmt.Sprintf("duplicate service name %s", service.Name),
				Token:   service.Token,
			}
		}
		services[service.Name] = service
	}

	return services, nil
}
