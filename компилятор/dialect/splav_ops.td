#ifndef SPLAV_OPS_TD
#define SPLAV_OPS_TD

include "mlir/IR/OpBase.td"
include "mlir/Interfaces/InferTypeOpInterface.td"

def SplavDialect : Dialect
{
    let name = "splav";
    let summary = "Диалект языка Сплав";
    let cppNamespace = "::splav::dialect";
}

class SplavOp<string mnemonic, list<Trait> traits = []> : Op<SplavDialect, mnemonic, traits>;

class SplavCheckedBinaryOp<string mnemonic> : SplavOp<mnemonic, [SameOperandsAndResultType]>
{
    let arguments = (ins AnySignlessInteger:$left, AnySignlessInteger:$right, BoolAttr:$is_signed,
        StrAttr:$type_name, StrAttr:$place);
    let results = (outs AnySignlessInteger:$result);
    let assemblyFormat = "$left `,` $right attr-dict `:` type($result)";
}

def AddOp : SplavCheckedBinaryOp<"add">
{
    let summary = "Сложение целых с ловушкой при переполнении";
}

def SubOp : SplavCheckedBinaryOp<"sub">
{
    let summary = "Вычитание целых с ловушкой при переполнении";
}

def MulOp : SplavCheckedBinaryOp<"mul">
{
    let summary = "Умножение целых с ловушкой при переполнении";
}

def DivOp : SplavCheckedBinaryOp<"div">
{
    let summary = "Деление целых с ловушкой на ноль и переполнение";
}

def RemOp : SplavCheckedBinaryOp<"rem">
{
    let summary = "Остаток от деления целых с ловушкой на ноль";
}

class SplavShiftOp<string mnemonic> : SplavOp<mnemonic>
{
    let arguments = (ins AnySignlessInteger:$value, AnySignlessInteger:$amount, BoolAttr:$is_signed,
        BoolAttr:$amount_signed, StrAttr:$type_name, StrAttr:$place);
    let results = (outs AnySignlessInteger:$result);
    let assemblyFormat = "$value `,` $amount attr-dict `:` type($value) `,` type($amount) `->` type($result)";
}

def ShiftLeftOp : SplavShiftOp<"shl">
{
    let summary = "Сдвиг влево с ловушкой при числе бит вне ширины";
}

def ShiftRightOp : SplavShiftOp<"shr">
{
    let summary = "Сдвиг вправо с ловушкой при числе бит вне ширины";
}

def NegateOp : SplavOp<"neg", [SameOperandsAndResultType]>
{
    let summary = "Смена знака с ловушкой при переполнении";
    let arguments = (ins AnySignlessInteger:$value, BoolAttr:$is_signed, StrAttr:$type_name, StrAttr:$place);
    let results = (outs AnySignlessInteger:$result);
    let assemblyFormat = "$value attr-dict `:` type($result)";
}

def CastOp : SplavOp<"cast">
{
    let summary = "Приведение целых с ловушкой при потере значения";
    let arguments = (ins AnySignlessInteger:$value, BoolAttr:$source_signed, BoolAttr:$target_signed,
        StrAttr:$type_name, StrAttr:$place);
    let results = (outs AnySignlessInteger:$result);
    let assemblyFormat = "$value attr-dict `:` type($value) `->` type($result)";
}

def CharCastOp : SplavOp<"to_char">
{
    let summary = "Приведение целого к `сим` с ловушкой вне скалярных значений Юникода";
    let arguments = (ins AnySignlessInteger:$value, BoolAttr:$source_signed, StrAttr:$place);
    let results = (outs I32:$result);
    let assemblyFormat = "$value attr-dict `:` type($value)";
}

def IfOp : SplavOp<"if">
{
    let summary = "Структурное ветвление с выходами из цикла и функции";
    let arguments = (ins I1:$condition);
    let regions = (region AnyRegion:$then_region, AnyRegion:$else_region);
    let assemblyFormat = "$condition $then_region `else` $else_region attr-dict";
}

def LoopOp : SplavOp<"loop">
{
    let summary = "Структурный цикл: условие, тело и шаг";
    let regions = (region AnyRegion:$condition, AnyRegion:$body, AnyRegion:$step);
    let assemblyFormat = "$condition `do` $body `step` $step attr-dict";
}

def ConditionOp : SplavOp<"condition", [Terminator]>
{
    let summary = "Конец условия цикла";
    let arguments = (ins I1:$value);
    let assemblyFormat = "$value attr-dict";
}

def YieldOp : SplavOp<"yield", [Terminator]>
{
    let summary = "Конец ветви или шага";
    let assemblyFormat = "attr-dict";
}

def BreakOp : SplavOp<"break", [Terminator]>
{
    let summary = "Выход из цикла, `depth` циклов наружу от ближайшего";
    let arguments = (ins I32Attr:$depth);
    let assemblyFormat = "$depth attr-dict";
}

def ContinueOp : SplavOp<"continue", [Terminator]>
{
    let summary = "Переход к шагу цикла, `depth` циклов наружу от ближайшего";
    let arguments = (ins I32Attr:$depth);
    let assemblyFormat = "$depth attr-dict";
}

def ReturnOp : SplavOp<"return", [Terminator]>
{
    let summary = "Возврат из функции из любого уровня вложенности";
    let arguments = (ins Variadic<AnyType>:$values);
    let assemblyFormat = "($values^ `:` type($values))? attr-dict";
}

#endif
