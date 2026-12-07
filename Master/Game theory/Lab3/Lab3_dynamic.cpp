// Лаба 3: параллельное решение динамических игр двух игроков с полной информацией
//
// Условие: "Un algoritm paralel pentru soluționarea jocurilor dinamice":
//   1) метод рекурсивной индукции: игра задана в развернутой форме (дерево);
//   2) решение биматричной игры: строится нормальная форма динамической игры
//      в развернутой форме, затем ищутся равновесия Нэша.
//
//mpiCC -o Lab3 Lab3.cpp
//mpirun -host compute-0-1:4 Lab3.exe tree_ex1.txt
//
// Формат файла дерева (строки с '#' и пустые строки пропускаются):
//   N                                 число вершин, id = 0..N-1, корень = 0
//   D id владелец k c1..ck a1..ak     решающая вершина: владелец 1 или 2,
//                                     k потомков c_i и k подписей действий a_i
//   T id u1 u2                        терминальная вершина: выигрыши игроков 1 и 2
// Каждый id описывается ровно один раз. Подписи действий - без пробелов.
//
// Число процессов должно делиться на floor(sqrt(p)): 1, 2, 3, 4, 6, 8, 9, ...
// Индексы в выводе - с нуля.

#include <mpi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <float.h>
#include <math.h>

#define MAXK 16
#define MAXLBL 32
#define MAXLINE 4096
#define MAX_STRATS 20000
#define STRBUF 8192

// ========== СТРУКТУРЫ ==========

typedef struct
{
    int terminal;            // 1 - терминальная вершина
    int owner;               // владелец решающей вершины: 1 или 2
    int k;                   // число действий
    int child[MAXK];         // потомки (id вершин)
    char label[MAXK][MAXLBL];// подписи действий
    double u1, u2;           // выигрыши (для терминальной)
} Node;

typedef struct
{
    int N;
    Node *nd;
} Tree;

// Нормальная форма: стратегии игроков как наборы выборов в их решающих вершинах
typedef struct
{
    int m1, m2;              // число решающих вершин игрока 1 и игрока 2
    int *J1, *J2;            // id решающих вершин (по возрастанию id)
    int *pos;                // позиция вершины в списке своего игрока
    long long *base1, *base2;// множители мультирадиксного кодирования стратегии
    long long n1, n2;        // число стратегий игроков
} NF;

typedef struct
{
    int rows, cols;          // размеры зоны
    int row_start, col_start;
} Zone;

typedef struct
{
    int i, j;                // индексы стратегий
    double a, b;             // выигрыши
} Eq;

// ========== ОШИБКИ ==========

static void die(int rank, const char *fmt, ...)
{
    va_list ap;
    if (rank == 0)
    {
        va_start(ap, fmt);
        vfprintf(stderr, fmt, ap);
        va_end(ap);
    }
    MPI_Abort(MPI_COMM_WORLD, 1);
}

// ========== ЧТЕНИЕ ДЕРЕВА ==========

static void read_tree(const char *fname, Tree *t, int rank)
{
    char line[MAXLINE];
    char *seen = NULL;
    int lineno = 0;

    t->N = 0;
    t->nd = NULL;

    FILE *f = fopen(fname, "r");
    if (!f)
        die(rank, "Не удалось открыть файл %s\n", fname);

    while (fgets(line, sizeof(line), f))
    {
        char *p = line;
        lineno++;
        while (*p == ' ' || *p == '\t')
            p++;
        if (*p == '\0' || *p == '\n' || *p == '\r' || *p == '#')
            continue;

        if (t->N == 0)
        {
            int N = 0;
            if (sscanf(p, "%d", &N) != 1 || N < 1)
                die(rank, "Строка %d: ожидалось число вершин N >= 1\n", lineno);
            t->N = N;
            t->nd = (Node *)calloc((size_t)N, sizeof(Node));
            seen = (char *)calloc((size_t)N, 1);
            if (!t->nd || !seen)
                die(rank, "Ошибка выделения памяти\n");
            continue;
        }

        char type = 0;
        int id = -1, n = 0;
        if (sscanf(p, " %c %d%n", &type, &id, &n) != 2 || id < 0 || id >= t->N)
            die(rank, "Строка %d: неверный id вершины\n", lineno);
        if (seen[id])
            die(rank, "Строка %d: вершина %d описана повторно\n", lineno, id);
        seen[id] = 1;
        p += n;

        Node *v = &t->nd[id];

        if (type == 'T')
        {
            v->terminal = 1;
            if (sscanf(p, "%lf %lf", &v->u1, &v->u2) != 2)
                die(rank, "Строка %d: для T ожидались два выигрыша\n", lineno);
        }
        else if (type == 'D')
        {
            int owner = 0, k = 0, c = 0;
            if (sscanf(p, "%d %d%n", &owner, &k, &c) != 2 ||
                (owner != 1 && owner != 2) || k < 1 || k > MAXK)
                die(rank, "Строка %d: неверный владелец (1 или 2) или число действий (1..%d)\n",
                    lineno, MAXK);
            v->owner = owner;
            v->k = k;
            p += c;

            for (int i = 0; i < k; i++)
            {
                int ch = -1;
                if (sscanf(p, "%d%n", &ch, &c) != 1 || ch < 0 || ch >= t->N || ch == id)
                    die(rank, "Строка %d: неверный потомок вершины %d\n", lineno, id);
                v->child[i] = ch;
                p += c;
            }
            for (int i = 0; i < k; i++)
            {
                if (sscanf(p, "%31s%n", v->label[i], &c) != 1)
                    die(rank, "Строка %d: не хватает подписи действия\n", lineno);
                p += c;
            }
        }
        else
        {
            die(rank, "Строка %d: тип вершины должен быть D или T\n", lineno);
        }
    }
    fclose(f);

    if (t->N == 0)
        die(rank, "Файл %s пуст\n", fname);
    for (int v = 0; v < t->N; v++)
        if (!seen[v])
            die(rank, "Вершина %d не описана в файле\n", v);
    free(seen);
}

// Высота вершины: 0 для терминальной, иначе 1 + максимум по потомкам
static int height_of(const Tree *t, int v, int *h)
{
    if (h[v] >= 0)
        return h[v];
    const Node *nd = &t->nd[v];
    if (nd->terminal)
        return h[v] = 0;
    int m = 0;
    for (int i = 0; i < nd->k; i++)
    {
        int hc = height_of(t, nd->child[i], h);
        if (hc > m)
            m = hc;
    }
    return h[v] = m + 1;
}

// ========== МЕТОД 1: ИНДУКЦИЯ НАЗАД (ПАРАЛЛЕЛЬНО ПО УРОВНЯМ) ==========

/**
 * Вершины одинаковой высоты независимы, поэтому обрабатываются параллельно:
 * вершины уровня h распределяются между процессами по кругу. После каждого
 * уровня результаты собираются MPI_Allreduce (каждая вершина считается одним
 * процессом, остальные вносят нули, поэтому сумма равна значению).
 */
static void backward_induction(const Tree *t, const int *hgt, int maxH,
                               double *V1, double *V2, int *best,
                               int numtask, int myrank)
{
    int N = t->N;
    double *buf = (double *)calloc((size_t)3 * N, sizeof(double));
    double *res = (double *)calloc((size_t)3 * N, sizeof(double));

    for (int v = 0; v < N; v++)
    {
        best[v] = -1;
        if (t->nd[v].terminal)
        {
            V1[v] = t->nd[v].u1;
            V2[v] = t->nd[v].u2;
        }
        else
        {
            V1[v] = 0.0;
            V2[v] = 0.0;
        }
    }

    for (int h = 1; h <= maxH; h++)
    {
        memset(buf, 0, (size_t)3 * N * sizeof(double));

        int cnt = 0;
        for (int v = 0; v < N; v++)
        {
            const Node *nd = &t->nd[v];
            if (nd->terminal || hgt[v] != h)
                continue;
            int mine = (cnt++ % numtask == myrank);
            if (!mine)
                continue;

            int bestA = 0;
            double bestVal = -DBL_MAX;
            for (int a = 0; a < nd->k; a++)
            {
                int c = nd->child[a];
                double val = (nd->owner == 1) ? V1[c] : V2[c];
                if (val > bestVal)
                {
                    bestVal = val;
                    bestA = a;
                }
            }
            int cb = nd->child[bestA];
            buf[3 * v] = (double)bestA;
            buf[3 * v + 1] = V1[cb];
            buf[3 * v + 2] = V2[cb];
        }

        MPI_Allreduce(buf, res, 3 * N, MPI_DOUBLE, MPI_SUM, MPI_COMM_WORLD);

        for (int v = 0; v < N; v++)
        {
            if (t->nd[v].terminal || hgt[v] != h)
                continue;
            best[v] = (int)res[3 * v];
            V1[v] = res[3 * v + 1];
            V2[v] = res[3 * v + 2];
        }
    }

    free(buf);
    free(res);
}

// ========== МЕТОД 2: НОРМАЛЬНАЯ ФОРМА ==========

static void build_nf(const Tree *t, NF *g, int rank)
{
    int N = t->N;
    g->m1 = 0;
    g->m2 = 0;
    for (int v = 0; v < N; v++)
    {
        if (t->nd[v].terminal)
            continue;
        if (t->nd[v].owner == 1)
            g->m1++;
        else
            g->m2++;
    }

    g->J1 = (int *)malloc((size_t)(g->m1 + 1) * sizeof(int));
    g->J2 = (int *)malloc((size_t)(g->m2 + 1) * sizeof(int));
    g->pos = (int *)malloc((size_t)N * sizeof(int));
    if (!g->J1 || !g->J2 || !g->pos)
        die(rank, "Ошибка выделения памяти для нормальной формы\n");

    int c1 = 0, c2 = 0;
    for (int v = 0; v < N; v++)
    {
        g->pos[v] = -1;
        if (t->nd[v].terminal)
            continue;
        if (t->nd[v].owner == 1)
        {
            g->pos[v] = c1;
            g->J1[c1++] = v;
        }
        else
        {
            g->pos[v] = c2;
            g->J2[c2++] = v;
        }
    }

    g->base1 = (long long *)malloc((size_t)(g->m1 + 1) * sizeof(long long));
    g->base2 = (long long *)malloc((size_t)(g->m2 + 1) * sizeof(long long));

    g->n1 = 1;
    for (int i = 0; i < g->m1; i++)
    {
        g->base1[i] = g->n1;
        g->n1 *= t->nd[g->J1[i]].k;
        if (g->n1 > MAX_STRATS)
            die(rank, "Слишком много стратегий игрока 1 (больше %d)\n", MAX_STRATS);
    }
    g->base1[g->m1] = g->n1;

    g->n2 = 1;
    for (int i = 0; i < g->m2; i++)
    {
        g->base2[i] = g->n2;
        g->n2 *= t->nd[g->J2[i]].k;
        if (g->n2 > MAX_STRATS)
            die(rank, "Слишком много стратегий игрока 2 (больше %d)\n", MAX_STRATS);
    }
    g->base2[g->m2] = g->n2;
}

/**
 * Выигрыши при паре стратегий (s1, s2): идем по дереву от корня,
 * в каждой решающей вершине берем действие, которое задает стратегия владельца.
 */
static void payoff(const Tree *t, const NF *g, long long s1, long long s2,
                   double *u1, double *u2)
{
    int v = 0;
    while (!t->nd[v].terminal)
    {
        const Node *nd = &t->nd[v];
        long long code;
        if (nd->owner == 1)
            code = (s1 / g->base1[g->pos[v]]) % nd->k;
        else
            code = (s2 / g->base2[g->pos[v]]) % nd->k;
        v = nd->child[(int)code];
    }
    *u1 = t->nd[v].u1;
    *u2 = t->nd[v].u2;
}

/**
 * Подпись стратегии игрока: "вершина:действие" для каждой его решающей вершины.
 */
static void strat_str(const Tree *t, const NF *g, int player, long long s,
                      char *out, size_t cap)
{
    int m = (player == 1) ? g->m1 : g->m2;
    const int *J = (player == 1) ? g->J1 : g->J2;
    const long long *base = (player == 1) ? g->base1 : g->base2;

    out[0] = '\0';
    if (m == 0)
    {
        snprintf(out, cap, "(нет решений)");
        return;
    }
    size_t len = 0;
    for (int i = 0; i < m; i++)
    {
        int v = J[i];
        int a = (int)((s / base[i]) % t->nd[v].k);
        int w = snprintf(out + len, cap - len, "%s%d:%s",
                         i ? ", " : "", v, t->nd[v].label[a]);
        if (w < 0 || (size_t)w >= cap - len)
            break;
        len += (size_t)w;
    }
}

static int cmp_eq(const void *a, const void *b)
{
    const Eq *p = (const Eq *)a;
    const Eq *q = (const Eq *)b;
    if (p->i != q->i)
        return p->i - q->i;
    return p->j - q->j;
}

/**
 * Делит матрицу rows x cols на зоны 2D-сеткой процессов (как в Lab1/Lab2).
 */
static Zone make_zone(int rows, int cols, int pr, int pc, int rank)
{
    int gi = rank / pc;
    int gj = rank % pc;

    int base_rows = rows / pr, extra_rows = rows % pr;
    int base_cols = cols / pc, extra_cols = cols % pc;

    Zone z;
    z.row_start = gi * base_rows + (gi < extra_rows ? gi : extra_rows);
    z.rows = base_rows + (gi < extra_rows ? 1 : 0);
    z.col_start = gj * base_cols + (gj < extra_cols ? gj : extra_cols);
    z.cols = base_cols + (gj < extra_cols ? 1 : 0);
    return z;
}

// ========== ОСНОВНАЯ ПРОГРАММА ==========

int main(int argc, char *argv[])
{
    int numtask, myrank;

    MPI_Init(&argc, &argv);
    MPI_Comm_rank(MPI_COMM_WORLD, &myrank);
    MPI_Comm_size(MPI_COMM_WORLD, &numtask);

    if (argc < 2)
    {
        if (myrank == 0)
            fprintf(stderr, "Использование: %s <файл_дерева>\n", argv[0]);
        MPI_Finalize();
        return 1;
    }

    // ========== ЧТЕНИЕ ДЕРЕВА (каждый процесс читает файл сам, он маленький) ==========

    Tree t;
    read_tree(argv[1], &t, myrank);
    int N = t.N;

    int *hgt = (int *)malloc((size_t)N * sizeof(int));
    for (int v = 0; v < N; v++)
        hgt[v] = -1;
    int maxH = 0;
    for (int v = 0; v < N; v++)
    {
        int h = height_of(&t, v, hgt);
        if (h > maxH)
            maxH = h;
    }

    NF g;
    build_nf(&t, &g, myrank);

    if (myrank == 0)
    {
        printf("\n===== Параллельное решение динамической игры (%d процессов) =====\n", numtask);
        printf("Файл: %s\n", argv[1]);
        printf("Вершин: %d, решающих вершин: игрок 1 - %d, игрок 2 - %d, высота дерева: %d\n",
               N, g.m1, g.m2, maxH);
        printf("Стратегий: игрок 1 - %lld, игрок 2 - %lld\n", g.n1, g.n2);
    }

    // ========== МЕТОД 1: ИНДУКЦИЯ НАЗАД ==========

    double *V1 = (double *)malloc((size_t)N * sizeof(double));
    double *V2 = (double *)malloc((size_t)N * sizeof(double));
    int *best = (int *)malloc((size_t)N * sizeof(int));

    MPI_Barrier(MPI_COMM_WORLD);
    double t_a = MPI_Wtime();
    backward_induction(&t, hgt, maxH, V1, V2, best, numtask, myrank);
    double time_bi = MPI_Wtime() - t_a;

    // Профиль SPNE как пара стратегий (индексы в нормальной форме)
    long long s1s = 0, s2s = 0;
    for (int i = 0; i < g.m1; i++)
        s1s += (long long)best[g.J1[i]] * g.base1[i];
    for (int i = 0; i < g.m2; i++)
        s2s += (long long)best[g.J2[i]] * g.base2[i];

    char s_buf1[STRBUF], s_buf2[STRBUF];
    if (myrank == 0)
    {
        strat_str(&t, &g, 1, s1s, s_buf1, sizeof(s_buf1));
        strat_str(&t, &g, 2, s2s, s_buf2, sizeof(s_buf2));

        printf("\n===== Метод 1: индукция назад (развернутая форма) =====\n");
        printf("Путь равновесия:\n");
        int v = 0;
        while (!t.nd[v].terminal)
        {
            int a = best[v];
            printf("  вершина %d (игрок %d) выбирает %s\n",
                   v, t.nd[v].owner, t.nd[v].label[a]);
            v = t.nd[v].child[a];
        }
        printf("Выигрыши на пути: (%.4f, %.4f)\n", t.nd[v].u1, t.nd[v].u2);
        printf("Выигрыши SPNE по индукции назад в корне: (%.4f, %.4f)\n", V1[0], V2[0]);
        printf("SPNE, стратегии игрока 1: %s\n", s_buf1);
        printf("SPNE, стратегии игрока 2: %s\n", s_buf2);
    }

    // ========== МЕТОД 2: НОРМАЛЬНАЯ ФОРМА -> БИМАТРИЧНАЯ ИГРА ==========

    int pr = (int)sqrt((double)numtask);
    int pc = (pr > 0) ? numtask / pr : 0;
    if (pr < 1 || pr * pc != numtask)
    {
        die(myrank, "Ошибка: число процессов %d не подходит для 2D сетки\n", numtask);
        MPI_Finalize();
        return 1;
    }

    int n1 = (int)g.n1, n2 = (int)g.n2;
    Zone my = make_zone(n1, n2, pr, pc, myrank);
    int lc = my.rows * my.cols;
    int cap = (lc > 0 ? lc : 1);

    double *A = (double *)malloc((size_t)cap * sizeof(double));
    double *B = (double *)malloc((size_t)cap * sizeof(double));
    if (!A || !B)
        die(myrank, "Процесс %d: ошибка выделения памяти\n", myrank);

    MPI_Barrier(MPI_COMM_WORLD);
    double t_b = MPI_Wtime();

    // Заполнение своей зоны нормальной формы
    for (int i = 0; i < my.rows; i++)
        for (int j = 0; j < my.cols; j++)
            payoff(&t, &g, my.row_start + i, my.col_start + j,
                   &A[i * my.cols + j], &B[i * my.cols + j]);

    // Шаг 1. Максимумы по столбцам A (по всем строкам игрока 1)
    double *colMaxLocal = (double *)malloc((size_t)n2 * sizeof(double));
    double *colMaxGlobal = (double *)malloc((size_t)n2 * sizeof(double));
    for (int j = 0; j < n2; j++)
        colMaxLocal[j] = -DBL_MAX;
    for (int j = 0; j < my.cols; j++)
    {
        double m = -DBL_MAX;
        for (int i = 0; i < my.rows; i++)
            if (A[i * my.cols + j] > m)
                m = A[i * my.cols + j];
        colMaxLocal[my.col_start + j] = m;
    }
    MPI_Allreduce(colMaxLocal, colMaxGlobal, n2, MPI_DOUBLE, MPI_MAX, MPI_COMM_WORLD);

    // Шаг 2. Максимумы по строкам B (по всем столбцам игрока 2)
    double *rowMaxLocal = (double *)malloc((size_t)n1 * sizeof(double));
    double *rowMaxGlobal = (double *)malloc((size_t)n1 * sizeof(double));
    for (int i = 0; i < n1; i++)
        rowMaxLocal[i] = -DBL_MAX;
    for (int i = 0; i < my.rows; i++)
    {
        double m = -DBL_MAX;
        for (int j = 0; j < my.cols; j++)
            if (B[i * my.cols + j] > m)
                m = B[i * my.cols + j];
        rowMaxLocal[my.row_start + i] = m;
    }
    MPI_Allreduce(rowMaxLocal, rowMaxGlobal, n1, MPI_DOUBLE, MPI_MAX, MPI_COMM_WORLD);

    // Шаг 3. Равновесия Нэша в своей зоне
    int *localIdx = (int *)malloc((size_t)2 * cap * sizeof(int));
    double *localVal = (double *)malloc((size_t)2 * cap * sizeof(double));
    int localNECount = 0;
    for (int i = 0; i < my.rows; i++)
    {
        for (int j = 0; j < my.cols; j++)
        {
            int gi = my.row_start + i;
            int gj = my.col_start + j;
            double a = A[i * my.cols + j];
            double b = B[i * my.cols + j];
            if (a == colMaxGlobal[gj] && b == rowMaxGlobal[gi])
            {
                localIdx[2 * localNECount] = gi;
                localIdx[2 * localNECount + 1] = gj;
                localVal[2 * localNECount] = a;
                localVal[2 * localNECount + 1] = b;
                localNECount++;
            }
        }
    }

    double time_nf = MPI_Wtime() - t_b;

    // Шаг 4. Сбор равновесий на процессе 0
    int *counts = NULL, *recvcounts = NULL, *displs = NULL;
    int totalNE = 0;
    int *allIdx = NULL;
    double *allVal = NULL;
    Eq *eqs = NULL;

    if (myrank == 0)
    {
        counts = (int *)malloc((size_t)numtask * sizeof(int));
        recvcounts = (int *)malloc((size_t)numtask * sizeof(int));
        displs = (int *)malloc((size_t)numtask * sizeof(int));
    }
    MPI_Gather(&localNECount, 1, MPI_INT, counts, 1, MPI_INT, 0, MPI_COMM_WORLD);
    if (myrank == 0)
    {
        for (int r = 0; r < numtask; r++)
        {
            recvcounts[r] = 2 * counts[r];
            displs[r] = 2 * totalNE;
            totalNE += counts[r];
        }
        allIdx = (int *)malloc((size_t)(2 * totalNE > 0 ? 2 * totalNE : 1) * sizeof(int));
        allVal = (double *)malloc((size_t)(2 * totalNE > 0 ? 2 * totalNE : 1) * sizeof(double));
    }
    MPI_Gatherv(localIdx, 2 * localNECount, MPI_INT,
                allIdx, recvcounts, displs, MPI_INT, 0, MPI_COMM_WORLD);
    MPI_Gatherv(localVal, 2 * localNECount, MPI_DOUBLE,
                allVal, recvcounts, displs, MPI_DOUBLE, 0, MPI_COMM_WORLD);

    double max_bi = 0.0, max_nf = 0.0;
    MPI_Reduce(&time_bi, &max_bi, 1, MPI_DOUBLE, MPI_MAX, 0, MPI_COMM_WORLD);
    MPI_Reduce(&time_nf, &max_nf, 1, MPI_DOUBLE, MPI_MAX, 0, MPI_COMM_WORLD);

    // ========== РЕЗУЛЬТАТЫ МЕТОДА 2 (процесс 0) ==========

    if (myrank == 0)
    {
        eqs = (Eq *)malloc((size_t)(totalNE > 0 ? totalNE : 1) * sizeof(Eq));
        for (int k = 0; k < totalNE; k++)
        {
            eqs[k].i = allIdx[2 * k];
            eqs[k].j = allIdx[2 * k + 1];
            eqs[k].a = allVal[2 * k];
            eqs[k].b = allVal[2 * k + 1];
        }
        qsort(eqs, (size_t)totalNE, sizeof(Eq), cmp_eq);

        printf("\n===== Метод 2: нормальная форма и равновесия Нэша =====\n");
        printf("Размер матрицы: %d x %d (строки - игрок 1, столбцы - игрок 2)\n", n1, n2);

        // Полная матрица выводится только для маленьких игр
        if ((long long)n1 * n2 <= 36)
        {
            printf("\nНормальная форма (выигрыши игроков):\n");
            printf("      ");
            for (int j = 0; j < n2; j++)
                printf("   s2=%-7d", j);
            printf("\n");
            for (int i = 0; i < n1; i++)
            {
                printf("s1=%-3d", i);
                for (int j = 0; j < n2; j++)
                {
                    double u1, u2;
                    payoff(&t, &g, i, j, &u1, &u2);
                    printf(" (%5.2f,%5.2f)", u1, u2);
                }
                printf("\n");
            }
        }

        printf("\nРавновесий Нэша в чистых стратегиях: %d\n", totalNE);
        if (totalNE == 0)
            printf("Равновесий в чистых стратегиях нет.\n");

        char b1[STRBUF], b2[STRBUF];
        for (int k = 0; k < totalNE; k++)
        {
            strat_str(&t, &g, 1, eqs[k].i, b1, sizeof(b1));
            strat_str(&t, &g, 2, eqs[k].j, b2, sizeof(b2));
            printf("\nНЕ %d: s1=%d, s2=%d, выигрыши (%.4f, %.4f)\n",
                   k + 1, eqs[k].i, eqs[k].j, eqs[k].a, eqs[k].b);
            printf("   игрок 1: %s\n", b1);
            printf("   игрок 2: %s\n", b2);
        }

        // Проверка: SPNE из метода 1 должен быть равновесием Нэша нормальной формы
        int found = -1;
        for (int k = 0; k < totalNE; k++)
            if (eqs[k].i == s1s && eqs[k].j == s2s)
                found = k;

        printf("\n===== Сравнение методов =====\n");
        printf("SPNE (метод 1): s1=%lld, s2=%lld\n", s1s, s2s);
        if (found >= 0)
        {
            int same = (fabs(eqs[found].a - V1[0]) < 1e-9) && (fabs(eqs[found].b - V2[0]) < 1e-9);
            printf("Профиль SPNE входит в равновесия Нэша: ДА\n");
            printf("Выигрыши совпадают с индукцией назад: %s\n", same ? "СОВПАДАЮТ" : "НЕ СОВПАДАЮТ");
        }
        else
        {
            printf("Профиль SPNE входит в равновесия Нэша: НЕТ (ошибка в одном из методов)\n");
        }

        printf("\nВремя метода 1 (индукция назад, max по процессам): %.6f с\n", max_bi);
        printf("Время метода 2 (нормальная форма + НЕ, max по процессам): %.6f с\n", max_nf);
    }

    // ========== ОСВОБОЖДЕНИЕ ПАМЯТИ ==========

    free(A);
    free(B);
    free(colMaxLocal);
    free(colMaxGlobal);
    free(rowMaxLocal);
    free(rowMaxGlobal);
    free(localIdx);
    free(localVal);
    free(V1);
    free(V2);
    free(best);
    free(hgt);
    free(g.J1);
    free(g.J2);
    free(g.pos);
    free(g.base1);
    free(g.base2);
    free(t.nd);
    if (myrank == 0)
    {
        free(counts);
        free(recvcounts);
        free(displs);
        free(allIdx);
        free(allVal);
        free(eqs);
    }

    MPI_Finalize();
    return 0;
}
