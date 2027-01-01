#include "p8_ir.h"

/* One line per instruction:
 *   v12 = BINARY + v10 v11 [args] {live} open tail @line */

static const char *const names[P8I_COUNT] = {
#define P8_IR_NAME(id, effects) #id,
    P8_IR_OPS(P8_IR_NAME)
#undef P8_IR_NAME
};

static const char *token(int t)
{
    switch (t) {
    case P8T_NOT: return "not";
    case P8T_SUB: return "-";
    case P8T_LEN: return "#";
    case P8T_BNOT: return "~";
    case P8T_PEEK: return "@";
    case P8T_MOD: return "%";
    case P8T_PEEK4: return "$";
    case P8T_ADD: return "+";
    case P8T_MUL: return "*";
    case P8T_DIV: return "/";
    case P8T_IDIV: return "\\";
    case P8T_POW: return "^";
    case P8T_CONCAT: return "..";
    case P8T_EQ: return "==";
    case P8T_NE: return "~=";
    case P8T_LT: return "<";
    case P8T_GT: return ">";
    case P8T_LE: return "<=";
    case P8T_GE: return ">=";
    case P8T_BAND: return "&";
    case P8T_BOR: return "|";
    case P8T_XOR: return "^^";
    case P8T_SHL: return "<<";
    case P8T_SHR: return ">>";
    case P8T_LSHR: return ">>>";
    case P8T_ROTL: return "<<>";
    case P8T_ROTR: return ">><";
    default: return "?";
    }
}

static void instruction(const P8Tree *tree, const P8Ir *ir, uint32_t n, FILE *out)
{
    const P8Ins *ins = &ir->ins[n];
    fprintf(out, "  v%u = %s", n, names[ins->op]);
    switch (ins->op) {
    case P8I_NUMBER: case P8I_PARAM: case P8I_UPCELL: case P8I_CLOSURE: case P8I_JUMP:
        fprintf(out, " %u", ins->a);
        break;
    case P8I_STRING: {
        const P8Node *node = &tree->node[ins->a];
        fputc(' ', out);
        fputc('x', out);
        for (uint32_t i = 0; i < node->size; ++i)
            fprintf(out, "%02x", (unsigned char)tree->pool[node->value + i]);
        break;
    }
    case P8I_UNARY: fprintf(out, " %s v%u", token(ins->sub), ins->a); break;
    case P8I_BINARY: fprintf(out, " %s v%u v%u", token(ins->sub), ins->a, ins->b); break;
    case P8I_SETLIST: case P8I_PICK: fprintf(out, " v%u %u", ins->a, ins->b); break;
    case P8I_CALL: case P8I_CELL: case P8I_LOAD: case P8I_FORNUM: fprintf(out, " v%u", ins->a); break;
    case P8I_INDEX: case P8I_SAVE: case P8I_FORNEXT: fprintf(out, " v%u v%u", ins->a, ins->b); break;
    case P8I_STORE: case P8I_FORTEST: case P8I_FORMORE:
        fprintf(out, " v%u v%u v%u", ins->a, ins->b, ins->c);
        break;
    case P8I_BRANCH: fprintf(out, " v%u %u %u", ins->a, ins->b, ins->c); break;
    default: break;
    }
    if (ins->nargs || ins->op == P8I_CALL || ins->op == P8I_RETURN) {
        fputs(" [", out);
        for (uint32_t i = 0; i < ins->nargs; ++i)
            fprintf(out, "%sv%u", i ? " " : "", ir->extra[ins->args + i]);
        fputc(']', out);
    }
    if (p8_ir_effects(ins) & (P8E_CALL | P8E_ALLOC)) {
        fputs(" {", out);
        for (uint32_t i = 0; i < ins->nlive; ++i)
            fprintf(out, "%sv%u", i ? " " : "", ir->extra[ins->live + i]);
        fputc('}', out);
    }
    if (ins->flags & P8I_OPEN) fputs(" open", out);
    if (ins->flags & P8I_TAIL) fputs(" tail", out);
    fprintf(out, " @%u\n", tree->node[ins->origin].line);
}

void p8_ir_print(const P8Tree *tree, const P8Ir *ir, FILE *out)
{
    for (uint32_t f = 0; f < ir->functions; ++f) {
        const P8IrFunction *function = &ir->function[f];
        fprintf(out, "function %u params %u upvalues %u%s\n", f, function->params,
                function->upvalues, function->vararg ? " vararg" : "");
        for (uint32_t b = function->first_block; b < function->first_block + function->blocks; ++b) {
            const P8Block *block = &ir->block[b];
            if (!block->last) continue; /* unreachable */
            fprintf(out, "block %u from", b);
            for (uint32_t i = 0; i < block->npreds; ++i)
                fprintf(out, " %u", ir->extra[block->preds + i]);
            fputc('\n', out);
            for (uint32_t p = block->phis; p; p = ir->ins[p].next) instruction(tree, ir, p, out);
            for (uint32_t n = block->first; n; n = ir->ins[n].next) instruction(tree, ir, n, out);
        }
    }
}
